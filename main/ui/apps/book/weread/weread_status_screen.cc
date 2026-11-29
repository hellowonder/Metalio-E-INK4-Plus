#include "weread_status_screen.h"

#include "ui/apps/book/book_screen.h"
#include "ui/apps/book/weread/weread_login_screen.h"
#include "ui/apps/book/weread/weread_shelf_screen.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "business/weread/weread_service.h"
#include "business/weread/weread_store.h"
#include "infra/tasks/task_create.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

namespace {
constexpr char kTag[] = "WeRead";
std::atomic<uint32_t> s_generation{0};
lv_obj_t* s_screen = nullptr;
struct StatusResult { uint32_t generation; bool can_enter_shelf; };

lv_obj_t* LoginScreen() {
    return CreateWeReadLoginScreen(CreateWeReadShelfScreenAfterLogin, BookScreen::Create,
                                   CreateWeReadOfflineShelfScreen);
}

void ApplyStatusResult(void* raw) {
    std::unique_ptr<StatusResult> result(static_cast<StatusResult*>(raw));
    if (!result || result->generation != s_generation.load() || !s_screen || lv_screen_active() != s_screen) return;
    ScreenLoadReplace(result->can_enter_shelf ? CreateWeReadShelfScreen() : LoginScreen());
}

void SessionWorker(void* raw) {
    const auto generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(raw));
    reader::weread::WeReadService service;
    const bool logged_in = service.IsLoggedIn();
    reader::weread::WeReadStore store;
    std::vector<reader::weread::RemoteBook> cached_books;
    bool cache_exists = false;
    const bool cache_ok = store.LoadShelf(cached_books, &cache_exists);
    // 缓存书架仍通过登录页的“离线进入”显式选择，避免无会话时误入在线模式。
    const bool can_enter_shelf = logged_in;
    ESP_LOGI(kTag, "status check complete logged_in=%d shelf_cache=%d generation=%u",
             logged_in ? 1 : 0, cache_ok && cache_exists ? 1 : 0, static_cast<unsigned>(generation));
    auto* result = new (std::nothrow) StatusResult{generation, can_enter_shelf};
    if (!result || !ScreenLvAsync(ApplyStatusResult, result)) {
        delete result;
        ESP_LOGW(kTag, "status result delivery failed");
    }
    vTaskDeleteWithCaps(nullptr);
}
}  // namespace

lv_obj_t* CreateWeReadStatusScreen() {
    const auto generation = s_generation.fetch_add(1) + 1;
    auto* root = lv_obj_create(nullptr);
    s_screen = root;
    lv_obj_add_event_cb(root, [](lv_event_t* e) {
        if (s_screen == lv_event_get_target(e)) {
            s_screen = nullptr;
            s_generation.fetch_add(1);
        }
    }, LV_EVENT_DELETE, nullptr);
    const auto bar = ScreenCreateStatusBar(root);
    auto* label = lv_label_create(root);
    if (const auto* font = fontpack_lv_font_ui()) lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, "正在检查微信读书登录状态…");
    lv_obj_align(label, LV_ALIGN_CENTER, 0, -UiSy(10));
    if (FirmwareCreateTask(SessionWorker, "weread_status", 8 * 1024,
                           reinterpret_cast<void*>(static_cast<uintptr_t>(generation)),
                           tskIDLE_PRIORITY + 2, nullptr, tskNO_AFFINITY,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(kTag, "could not start status check worker");
        lv_label_set_text(label, "无法检查登录状态，请返回重试");
    }
    VkKey_AttachScreen(root, "weread_status");
    (void)bar;
    return root;
}
