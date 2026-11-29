#include "weread_login_screen.h"

#include "ui/common/widgets/ui_qrcode.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "business/weread/weread_service.h"
#include "business/weread/weread_error_text.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "infra/tasks/task_create.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <lvgl.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <string>

namespace {
constexpr const char* TAG = "WeRead";
constexpr uint32_t kPollIntervalMs = 1800;
enum class MessageKind { kStatus, kQr, kAuthenticated };
struct WeReadLoginUiMessage {
    uint32_t generation = 0;
    uint32_t login_attempt = 0;
    MessageKind kind = MessageKind::kStatus;
    std::string text;
    std::string qr_url;
};

std::atomic<uint32_t> s_generation{0};
std::atomic<uint32_t> s_login_attempt{0};
std::atomic<bool> s_worker_alive{false};
lv_obj_t* s_status = nullptr;
lv_obj_t* s_qr_frame = nullptr;
lv_obj_t* s_qr = nullptr;
lv_obj_t* s_qr_error = nullptr;
WeReadScreenFactory s_on_success = nullptr;
WeReadScreenFactory s_on_cancel = nullptr;
WeReadScreenFactory s_on_offline = nullptr;

// 跨 section 的调用声明：Model 通过它们投递消息，协调层负责具体线程切换。
std::unique_ptr<WeReadLoginUiMessage> MakeMessage(uint32_t generation, uint32_t login_attempt,
                                                  MessageKind kind, const char* text);
void PostMessage(std::unique_ptr<WeReadLoginUiMessage> message);
void LoginWorker(void* raw);

// =============================================================================
// UI：在 LVGL/UI 线程中处理页面消息、事件回调并创建控件。
// =============================================================================
/**
 * @brief 在 LVGL 线程执行业务消息处理，更新状态、二维码或页面。
 * @param message 由协调层转交的登录 UI 消息；本函数消费其所有权。
 * @note 由 ApplyMessage 在 LVGL/UI 线程调用。
 */
void HandleUiMessage(std::unique_ptr<WeReadLoginUiMessage> message) {
    // 页面已销毁或重建时，忽略旧任务排队的消息，避免访问失效的 LVGL 对象。
    if (!message || message->generation != s_generation.load(std::memory_order_acquire) ||
        message->login_attempt != s_login_attempt.load(std::memory_order_acquire) || !s_status) {
        if (message) ESP_LOGI(TAG, "drop stale login UI message generation=%u/%u attempt=%u/%u kind=%d",
                              static_cast<unsigned>(message->generation),
                              static_cast<unsigned>(s_generation.load(std::memory_order_relaxed)),
                              static_cast<unsigned>(message->login_attempt),
                              static_cast<unsigned>(s_login_attempt.load(std::memory_order_relaxed)),
                              static_cast<int>(message->kind));
        return;
    }
    ESP_LOGI(TAG, "apply login UI message generation=%u attempt=%u kind=%d",
             static_cast<unsigned>(message->generation), static_cast<unsigned>(message->login_attempt),
             static_cast<int>(message->kind));
    if (message->kind == MessageKind::kAuthenticated) {
        // 使用调用方提供的页面工厂，登录 screen 不依赖测试书架或正式书架的具体实现。
        auto factory = s_on_success;
        if (factory) ScreenLoadReplace(factory());
        return;
    }
    // 状态和二维码更新都在 LVGL 线程执行。
    lv_label_set_text(s_status, message->text.c_str());
    if (message->kind == MessageKind::kQr && s_qr && s_qr_frame) {
        ESP_LOGI(TAG, "login QR show begin frame=%p qr=%p tick_stack_hwm=%u bytes",
                 static_cast<void*>(s_qr_frame), static_cast<void*>(s_qr),
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
        lv_obj_remove_flag(s_qr_frame, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGI(TAG, "login QR frame shown; updating QR bytes=%u",
                 static_cast<unsigned>(message->qr_url.size()));
        const lv_result_t result = lv_qrcode_update(s_qr, message->qr_url.data(), message->qr_url.size());
        ESP_LOGI(TAG, "login QR update finished result=%d tick_stack_hwm=%u bytes",
                 static_cast<int>(result),
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
        if (result != LV_RESULT_OK) {
            lv_obj_add_flag(s_qr, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_qr_error, "二维码生成失败，请点击刷新重试");
            lv_obj_remove_flag(s_qr_error, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_status, "二维码暂时无法显示");
        } else {
            lv_obj_remove_flag(s_qr, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_qr_error, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (message->kind == MessageKind::kStatus) {
        // 获取或轮询二维码失败时保持登录页，错误信息放在二维码区域，底部操作仍可用。
        if (s_qr_frame) lv_obj_add_flag(s_qr_frame, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_qr, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_qr_error, message->text.c_str());
        lv_obj_remove_flag(s_qr_error, LV_OBJ_FLAG_HIDDEN);
    }
}

/**
 * @brief 页面销毁事件：使本页后台任务和待处理消息失效，并清理控件引用。
 * @param event LVGL 删除事件，user_data 中保存页面 generation。
 * @note 由 LVGL 在页面对象删除时，于 LVGL/UI 线程调用。
 */
void OnScreenDeleted(lv_event_t* event) {
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    uint32_t expected = generation;
    if (s_generation.compare_exchange_strong(expected, generation + 1, std::memory_order_acq_rel)) {
        ESP_LOGI(TAG, "login screen deleted generation=%u", static_cast<unsigned>(generation));
        s_status = nullptr;
        s_qr_frame = nullptr;
        s_qr = nullptr;
        s_qr_error = nullptr;
        s_on_success = nullptr;
        s_on_cancel = nullptr;
        s_on_offline = nullptr;
    }
}

/**
 * @brief 处理触摸返回按钮，切换到调用方指定的取消目标页。
 * @param event LVGL 点击事件；硬件键调用时可以传 nullptr。
 * @note 触摸路径由 LVGL/UI 线程调用；硬件键路径由 UI 线程的虚拟键分发器调用。
 */
void OnBack(lv_event_t*) {
    auto factory = s_on_cancel;
    if (factory) ScreenLoadReplace(factory());
}

/** @brief 使用登录页调用方指定的离线目标页，不启动任何网络任务。 */
void OnOffline(lv_event_t*) {
    auto factory = s_on_offline;
    if (factory) ScreenLoadReplace(factory());
}

/**
 * @brief 请求后台为当前登录页申请一张新二维码。
 * @note 由 LVGL/UI 线程通过刷新按钮调用；网络请求仍由后台登录任务执行。
 */
void OnRefreshQr(lv_event_t*) {
    const uint32_t attempt = s_login_attempt.fetch_add(1, std::memory_order_acq_rel) + 1;
    ESP_LOGI(TAG, "login QR refresh requested attempt=%u", static_cast<unsigned>(attempt));
    if (s_status) lv_label_set_text(s_status, "正在申请新的登录二维码…");
    if (s_qr_frame) lv_obj_add_flag(s_qr_frame, LV_OBJ_FLAG_HIDDEN);
    if (s_qr_error) lv_obj_add_flag(s_qr_error, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief 处理登录页的实体虚拟键短按。
 * @param key_name 键名；vk_prev 和 vk_home 执行返回，其他键交给默认行为。
 * @return true 表示本页已消费按键，false 表示继续走系统默认分发。
 * @note 由 VkKey_Dispatch 在 UI 线程调用。
 */
bool OnLoginVkKey(const char* key_name) {
    if (!key_name) return false;
    // 登录页上的实体返回键和短按 Home 都执行页面上的“返回”动作。
    if (std::strcmp(key_name, "vk_prev") == 0 || std::strcmp(key_name, "vk_home") == 0) {
        OnBack(nullptr);
        return true;
    }
    // vk_next 没有页面动作，交给系统默认处理。
    return false;
}

/**
 * @brief 创建登录页标签并应用统一的宽度、字体和文字颜色。
 * @param parent 标签的父 LVGL 对象。
 * @param text 初始文本。
 * @param width 标签宽度。
 * @param font 标签字体。
 * @return 创建的标签对象。
 * @note 由 CreateWeReadLoginScreen 在 LVGL/UI 线程构建页面时调用。
 */
lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, lv_coord_t width, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_black(), 0);
    return label;
}

/**
 * @brief 创建登录页操作按钮，使用黑底和居中的白字。
 * @note 由 CreateWeReadLoginScreen 在 LVGL/UI 线程调用。
 */
void MakeActionButton(lv_obj_t* parent, const char* text, const lv_font_t* font,
                      lv_event_cb_t on_click, lv_coord_t width) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_set_size(button, width, UiSy(48));
    lv_obj_set_style_bg_color(button, lv_color_black(), 0);
    lv_obj_set_style_radius(button, UiSx(6), 0);
    HapticAttachClick(button);
    lv_obj_add_event_cb(button, on_click, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = MakeLabel(button, text, width - UiSx(16), font);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);
}

}  // namespace

/**
 * @brief 创建 WeRead 扫码登录页面并启动后台登录任务。
 * @param on_success 登录成功后调用的页面工厂。
 * @param on_cancel 用户返回时调用的页面工厂。
 * @return 新建的 LVGL 页面对象；调用方负责加载该页面。
 * @note 必须由 LVGL/UI 线程调用，因为函数会创建和配置 LVGL 对象。
 */
lv_obj_t* CreateWeReadLoginScreen(WeReadScreenFactory on_success, WeReadScreenFactory on_cancel,
                                  WeReadScreenFactory on_offline) {
    // 为本次页面分配代次。后台任务和 UI 消息都携带此值，用来丢弃离开页面后才到达的旧结果。
    const uint32_t generation = s_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    s_login_attempt.fetch_add(1, std::memory_order_acq_rel);
    ESP_LOGI(TAG, "login screen created generation=%u", static_cast<unsigned>(generation));

    // 登录页不决定成功后去哪：由调用方传入成功页和取消页工厂，方便测试页与正式书架复用。
    s_on_success = on_success;
    s_on_cancel = on_cancel;
    s_on_offline = on_offline ? on_offline : on_cancel;

    // 页面使用项目字体包；字体不可用时退回 LVGL 默认字体。
    const lv_font_t* title_font = fontpack_lv_font_get(30, 4);
    if (!title_font) title_font = LV_FONT_DEFAULT;
    const lv_font_t* body_font = fontpack_lv_font_ui();
    if (!body_font) body_font = LV_FONT_DEFAULT;

    // 创建全屏白底纵向布局。登录页被删除时会使本代次失效，并清空本页控件指针。
    lv_obj_t* root = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, OnScreenDeleted, LV_EVENT_DELETE,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(generation)));
    // 注册实体键回调。vk_prev / vk_home 短按由本页处理，长按仍走全局策略。
    VkKeyScreenDesc key_desc{};
    key_desc.on_key = OnLoginVkKey;
    VkKey_AttachScreen(root, "weread_login", key_desc);

    const auto status_bar = ScreenCreateStatusBar(root);
    const lv_coord_t footer_height = UiSy(54);
    const lv_coord_t bottom_margin = UiSy(20);
    lv_obj_t* content = lv_obj_create(root);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, LV_PCT(100), LV_VER_RES - status_bar.height - footer_height - bottom_margin);
    lv_obj_align(content, LV_ALIGN_TOP_MID, 0, status_bar.height);
    lv_obj_set_style_pad_all(content, UiSx(20), 0);
    lv_obj_set_style_pad_row(content, UiSy(18), 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);

    lv_obj_t* title = MakeLabel(content, "微信读书登录", LV_PCT(100), title_font);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

    // 网络任务通过异步消息更新这行状态文字。
    s_status = MakeLabel(content, "正在申请登录二维码…", LV_PCT(100), body_font);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);

    // 先创建二维码控件但暂时隐藏；拿到服务端返回的 URL 后再更新并显示。
    s_qr = UiCreateQrCode(content, UiSx(240));
    s_qr_frame = lv_obj_get_parent(s_qr);
    lv_obj_add_flag(s_qr_frame, LV_OBJ_FLAG_HIDDEN);
    s_qr_error = MakeLabel(content, "", LV_PCT(100), body_font);
    lv_obj_set_style_text_align(s_qr_error, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_qr_error, LV_OBJ_FLAG_HIDDEN);

    // 操作行固定在页面底部，二维码显隐时按钮位置保持稳定。
    lv_obj_t* actions = lv_obj_create(root);
    lv_obj_remove_style_all(actions);
    lv_obj_set_size(actions, LV_PCT(100), footer_height);
    lv_obj_align(actions, LV_ALIGN_BOTTOM_MID, 0, -bottom_margin);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(actions, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(actions, UiSx(6), 0);
    lv_obj_remove_flag(actions, LV_OBJ_FLAG_SCROLLABLE);
    const lv_coord_t action_width = UiSx(112);
    MakeActionButton(actions, "返回", body_font, OnBack, action_width);
    MakeActionButton(actions, "离线进入", body_font, OnOffline, action_width);
    MakeActionButton(actions, "刷新二维码", body_font, OnRefreshQr, action_width);

    // 登录请求和轮询会阻塞，因此放进独立任务，避免卡住 LVGL 事件处理。
    // alive 标志防止旧网络请求尚未结束时重复启动登录任务。
    bool worker_expected = false;
    if (!s_worker_alive.compare_exchange_strong(worker_expected, true, std::memory_order_acq_rel)) {
        ESP_LOGW(TAG, "login worker still exiting generation=%u", static_cast<unsigned>(generation));
        lv_label_set_text(s_status, "上一次登录请求仍在结束，请稍后重试");
    } else if (FirmwareCreateTask(LoginWorker, "weread_login", 16 * 1024,
                                  reinterpret_cast<void*>(static_cast<uintptr_t>(generation)),
                                  tskIDLE_PRIORITY + 2, nullptr, 0,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        // 创建任务失败时释放占用标志，并在页面上给出可见错误。
        s_worker_alive.store(false, std::memory_order_release);
        ESP_LOGW(TAG, "failed to create login worker generation=%u", static_cast<unsigned>(generation));
        lv_label_set_text(s_status, "无法启动登录任务，请返回后重试");
    }
    return root;
}

namespace {

// =============================================================================
// Model：执行微信读书登录和轮询，不直接操作 LVGL 对象。
// =============================================================================

/**
 * @brief 将 WeReadService 错误转换为面向用户的中文提示。
 * @param error 服务层返回的错误码。
 * @return 静态错误提示字符串。
 * @note 由 PerformLoginFlow 在 weread_login FreeRTOS 任务中调用。
 */
/**
 * @brief 执行扫码登录流程，并通过异步消息通知 UI。
 * @param generation 登录页面代次；页面离开后该值会失效，任务停止继续轮询。
 * @note 由 LoginWorker 在 weread_login FreeRTOS 任务中调用；不可在 LVGL/UI 线程直接运行。
 */
void PerformLoginFlow(uint32_t generation) {
    reader::weread::WeReadService service;
    reader::weread::Error error = reader::weread::Error::kNone;
    uint32_t handled_attempt = 0;
    ESP_LOGI(TAG, "login flow started generation=%u", static_cast<unsigned>(generation));
    while (generation == s_generation.load(std::memory_order_acquire)) {
        const uint32_t attempt = s_login_attempt.load(std::memory_order_acquire);
        if (attempt == handled_attempt) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        handled_attempt = attempt;

        std::string qr_url;
        ESP_LOGI(TAG, "requesting login QR generation=%u attempt=%u",
                 static_cast<unsigned>(generation), static_cast<unsigned>(attempt));
        if (!service.BeginLogin(qr_url, error)) {
            if (attempt != s_login_attempt.load(std::memory_order_acquire)) continue;
            ESP_LOGW(TAG, "login QR request failed generation=%u attempt=%u error=%d",
                     static_cast<unsigned>(generation), static_cast<unsigned>(attempt), static_cast<int>(error));
            PostMessage(MakeMessage(generation, attempt, MessageKind::kStatus,
                                    reader::weread::ErrorText(error)));
            continue;
        }
        if (attempt != s_login_attempt.load(std::memory_order_acquire)) continue;
        ESP_LOGI(TAG, "login QR ready generation=%u attempt=%u",
                 static_cast<unsigned>(generation), static_cast<unsigned>(attempt));

        auto qr = MakeMessage(generation, attempt, MessageKind::kQr, "请使用微信扫描二维码登录");
        qr->qr_url = std::move(qr_url);
        PostMessage(std::move(qr));

        uint32_t poll_count = 0;
        while (generation == s_generation.load(std::memory_order_acquire) &&
               attempt == s_login_attempt.load(std::memory_order_acquire)) {
            vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
            if (generation != s_generation.load(std::memory_order_acquire) ||
                attempt != s_login_attempt.load(std::memory_order_acquire)) break;
            const auto result = service.PollLogin(error);
            if (attempt != s_login_attempt.load(std::memory_order_acquire)) break;
            ++poll_count;
            if (result == reader::weread::LoginPoll::kWaiting) {
                if (poll_count == 1 || poll_count % 10 == 0)
                    ESP_LOGI(TAG, "login still waiting generation=%u attempt=%u polls=%u",
                             static_cast<unsigned>(generation), static_cast<unsigned>(attempt),
                             static_cast<unsigned>(poll_count));
                continue;
            }
            if (result != reader::weread::LoginPoll::kAuthenticated) {
                ESP_LOGW(TAG, "login poll ended generation=%u attempt=%u result=%d error=%d polls=%u",
                         static_cast<unsigned>(generation), static_cast<unsigned>(attempt),
                         static_cast<int>(result), static_cast<int>(error), static_cast<unsigned>(poll_count));
                PostMessage(MakeMessage(generation, attempt, MessageKind::kStatus,
                                        reader::weread::ErrorText(error)));
                break;
            }
            ESP_LOGI(TAG, "login authenticated generation=%u attempt=%u polls=%u",
                     static_cast<unsigned>(generation), static_cast<unsigned>(attempt),
                     static_cast<unsigned>(poll_count));
            PostMessage(MakeMessage(generation, attempt, MessageKind::kStatus, "登录成功，正在返回…"));
            PostMessage(MakeMessage(generation, attempt, MessageKind::kAuthenticated, nullptr));
            return;
        }
    }
}


// =============================================================================
// Coordination：在线程/框架边界传递消息，并作为 FreeRTOS 任务入口。
// =============================================================================

/**
 * @brief 创建一条带页面代次和消息类型的 UI 消息。
 * @param generation 消息所属页面的代次。
 * @param login_attempt 消息所属二维码申请轮次，用于忽略刷新前的过期结果。
 * @param kind 状态、二维码或登录成功消息类型。
 * @param text 要显示的状态文本；nullptr 按空字符串处理。
 * @return 新建消息的唯一所有权指针。
 * @note 由 PerformLoginFlow 在 weread_login FreeRTOS 任务中调用。
 */
std::unique_ptr<WeReadLoginUiMessage> MakeMessage(uint32_t generation, uint32_t login_attempt,
                                                  MessageKind kind, const char* text) {
    auto message = std::make_unique<WeReadLoginUiMessage>();
    message->generation = generation;
    message->login_attempt = login_attempt;
    message->kind = kind;
    message->text = text ? text : "";
    return message;
}

// -----------------------------------------------------------------------------
// 这些函数只负责外部回调适配、消息转发和 FreeRTOS 任务收尾；业务逻辑
// 分别由 UI 与 Model section 中的函数处理。
// -----------------------------------------------------------------------------

/**
 * @brief LVGL 异步回调入口，将类型擦除的参数还原后交给 UI 处理函数。
 * @param raw ScreenLvAsync 携带的 WeReadLoginUiMessage*；所有权转交给 HandleUiMessage。
 * @note 由 ScreenLvAsync 在 LVGL/UI 线程调用；后台任务不得直接调用。
 */
void ApplyMessage(void* raw) {
    HandleUiMessage(std::unique_ptr<WeReadLoginUiMessage>(static_cast<WeReadLoginUiMessage*>(raw)));
}

/**
 * @brief 将后台消息投递到 LVGL/UI 线程。
 * @param message 待投递消息；成功时 ApplyMessage 接管所有权，失败时自动释放。
 * @note 由 PerformLoginFlow 在 weread_login FreeRTOS 任务中调用。
 */
void PostMessage(std::unique_ptr<WeReadLoginUiMessage> message) {
    if (!ScreenLvAsync(ApplyMessage, message.get())) {
        ESP_LOGW(TAG, "failed to queue login UI message generation=%u attempt=%u kind=%d",
                 static_cast<unsigned>(message->generation), static_cast<unsigned>(message->login_attempt),
                 static_cast<int>(message->kind));
        return;
    }
    message.release();
}

/**
 * @brief FreeRTOS 登录任务入口，调用登录流程并完成任务收尾。
 * @param raw 页面创建时传入的 generation 编号。
 * @note 由 FreeRTOS 调度器在线程 weread_login 中调用。
 */
void LoginWorker(void* raw) {
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(raw));
    ESP_LOGI(TAG, "login worker started generation=%u", static_cast<unsigned>(generation));
    PerformLoginFlow(generation);
    ESP_LOGI(TAG, "login worker stack high-water mark=%u bytes",
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    s_worker_alive.store(false, std::memory_order_release);
    ESP_LOGI(TAG, "login worker stopped generation=%u", static_cast<unsigned>(generation));
    vTaskDeleteWithCaps(nullptr);
}

}  // namespace

