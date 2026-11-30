#include "weread_articles_screen.h"

#include "business/reader/reader_types.h"
#include "business/weread/weread_error_text.h"
#include "business/weread/weread_service.h"
#include "business/weread/weread_store.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "ui/apps/book/book_screen_priv.h"
#include "ui/apps/book/reader/book_open_worker.h"
#include "ui/apps/book/shelf/book_detail.h"
#include "ui/apps/book/weread/weread_shelf_screen.h"
#include "ui/apps/book/weread/weread_login_screen.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {
constexpr const char* kTag = "WeRead";
constexpr uint32_t kListWorkerStack = 16 * 1024;

struct ArticleRow {
    reader::weread::RemoteArticle article;
    bool cached = false;
};

struct UiMessage {
    uint32_t generation = 0;
    std::vector<ArticleRow> rows;
    uint32_t next_offset = 0;
    bool can_load_more = false;
    bool append = false;
    bool authentication_required = false;
    std::string status;
};

struct WorkerArg {
    uint32_t generation = 0;
    uint32_t offset = 0;
    std::string account_id;
};

std::atomic<uint32_t> s_generation{0};
std::atomic<bool> s_worker_alive{false};
std::atomic<uint32_t> s_active_worker_generation{0};
std::string s_account_id;
std::string s_account_title;
std::vector<ArticleRow> s_rows;
uint32_t s_next_offset = 0;
bool s_can_load_more = false;
lv_obj_t* s_root = nullptr;
lv_obj_t* s_rows_box = nullptr;
lv_obj_t* s_status = nullptr;
lv_obj_t* s_next = nullptr;
lv_obj_t* s_prev = nullptr;
lv_obj_t* s_page_label = nullptr;
size_t s_first = 0;
size_t s_page_size = 1;
std::string s_selected_id;
std::string s_error;
bool s_loading = false;
void RenderPage();
lv_obj_t* s_refresh_button = nullptr;
bool s_has_local_session = false;

lv_obj_t* CreateArticleLoginScreen() {
    return CreateWeReadLoginScreen(CreateWeReadArticlesScreenAfterLogin,
                                   CreateWeReadArticlesScreenFromState);
}
lv_obj_t* s_more_button = nullptr;

void FinishWorker(uint32_t generation) {
    uint32_t expected = generation;
    if (s_active_worker_generation.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
        s_worker_alive.store(false, std::memory_order_release);
    }
}

bool IsCached(const std::string& account, const std::string& review_id) {
    reader::weread::WeReadStore store;
    const auto path = store.ArticleEpubPath(account, review_id);
    if (path.empty()) return false;
    SdAccessTransaction access;
    struct stat info{};
    return access && stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

std::vector<reader::weread::RemoteArticle> MergeArticles(
    const std::vector<reader::weread::RemoteArticle>& old_items,
    const std::vector<reader::weread::RemoteArticle>& new_items) {
    std::vector<reader::weread::RemoteArticle> merged;
    merged.reserve(std::min<size_t>(1024, old_items.size() + new_items.size()));
    auto add = [&](const reader::weread::RemoteArticle& article) {
        const auto found = std::find_if(merged.begin(), merged.end(), [&](const auto& value) {
            return value.review_id == article.review_id;
        });
        if (found != merged.end()) {
            if (!article.title.empty()) found->title = article.title;
            found->create_time = std::max(found->create_time, article.create_time);
            return;
        }
        if (merged.size() < 1024) merged.push_back(article);
    };
    for (const auto& item : new_items) add(item);
    for (const auto& item : old_items) add(item);
    std::stable_sort(merged.begin(), merged.end(), [](const auto& a, const auto& b) {
        return a.create_time > b.create_time;
    });
    return merged;
}

void SetListError(const std::string& text) {
    lv_label_set_text(s_status, text.c_str());
    if (text.empty()) lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(s_status, LV_OBJ_FLAG_HIDDEN);
}

void HandleMessage(void* raw) {
    std::unique_ptr<UiMessage> message(static_cast<UiMessage*>(raw));
    if (!message || message->generation != s_generation.load(std::memory_order_acquire) || !s_root) return;
    if (message->authentication_required) {
        ScreenLoadReplace(CreateArticleLoginScreen());
        return;
    }
    const size_t previous_count = s_rows.size();
    if (message->append) {
        for (auto& row : message->rows) {
            if (std::none_of(s_rows.begin(), s_rows.end(), [&](const ArticleRow& existing) {
                    return existing.article.review_id == row.article.review_id;
                })) s_rows.push_back(std::move(row));
        }
    } else {
        s_rows = std::move(message->rows);
    }
    s_next_offset = message->next_offset;
    s_can_load_more = message->can_load_more;
    s_loading = false;
    s_error = std::move(message->status);
    if (!message->append) s_first = 0;
    SetListError(s_error);
    if (message->append && previous_count < s_rows.size()) {
        s_first = previous_count;
    }
    RenderPage();
    lv_obj_clear_state(s_refresh_button, LV_STATE_DISABLED);
}

void RenderPage() {
    lv_obj_update_layout(s_root);
    lv_obj_clean(s_rows_box);
    const lv_font_t* font = fontpack_lv_font_ui();
    if (!font) font = LV_FONT_DEFAULT;
    const lv_font_t* article_font = fontpack_lv_font_get(24, 4);
    if (!article_font) article_font = font;
    const int gap = UiSy(5);
    const int title_height = 2 * article_font->line_height + UiSy(2);
    const int row_height = title_height + font->line_height + UiSy(16);
    s_page_size = std::max<int>(1, (lv_obj_get_content_height(s_rows_box) + gap) / (row_height + gap));
    s_first = std::min(s_first, s_rows.empty() ? size_t(0) : s_rows.size() - 1);
    s_first -= s_first % s_page_size;
    lv_label_set_text_fmt(s_page_label, "第 %u 页", static_cast<unsigned>(s_first / s_page_size + 1));
    auto enable = [](lv_obj_t* button, bool enabled) {
        if (enabled) lv_obj_clear_state(button, LV_STATE_DISABLED);
        else lv_obj_add_state(button, LV_STATE_DISABLED);
    };
    if (s_can_load_more) lv_obj_remove_flag(s_more_button, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_more_button, LV_OBJ_FLAG_HIDDEN);
    enable(s_more_button, !s_loading);
    enable(s_prev, !s_loading && s_first > 0);
    enable(s_next, !s_loading && (s_first + s_page_size < s_rows.size() || s_can_load_more));
    for (size_t i = s_first; i < std::min(s_rows.size(), s_first + s_page_size); ++i) {
        const auto& row = s_rows[i];
        lv_obj_t* button = lv_button_create(s_rows_box);
        lv_obj_set_width(button, LV_PCT(100));
        lv_obj_set_height(button, row_height);
        lv_obj_set_style_bg_color(button, lv_color_white(), 0);
        lv_obj_set_style_bg_color(button, lv_color_make(235, 235, 235), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(button, 1, 0);
        lv_obj_set_style_border_color(button, lv_color_make(190, 190, 190), 0);
        lv_obj_set_style_radius(button, UiSx(4), 0);
        lv_obj_set_style_pad_hor(button, UiSx(10), 0);
        lv_obj_set_style_pad_ver(button, UiSy(5), 0);
        if (row.article.review_id == s_selected_id) {
            auto* marker = lv_obj_create(button);
            lv_obj_remove_style_all(marker);
            lv_obj_set_size(marker, UiSx(3), LV_PCT(60));
            lv_obj_set_style_bg_color(marker, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(marker, LV_OPA_COVER, 0);
            lv_obj_align(marker, LV_ALIGN_LEFT_MID, -UiSx(6), 0);
            lv_obj_remove_flag(marker, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(marker, LV_OBJ_FLAG_SCROLLABLE);
        }
        HapticAttachClick(button);
        lv_obj_add_event_cb(button, [](lv_event_t* event) {
            const auto index = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
            if (index >= s_rows.size()) return;
            if (s_loading) return;
            const auto& row = s_rows[index];
            s_selected_id = row.article.review_id;
            ESP_LOGI(kTag, "article selected account=%s review=%s cached=%d",
                     s_account_id.c_str(), row.article.review_id.c_str(), row.cached ? 1 : 0);
            auto& state = Book_State();
            BookInfo info;
            reader::weread::WeReadStore store;
            info.path = store.ArticleEpubPath(s_account_id, row.article.review_id);
            info.title = row.article.title;
            info.author = s_account_title;
            info.format = BookFormat::kEpub;
            info.source = BookSource::kWeReadArticle;
            info.source_id = row.article.review_id;
            info.source_parent_id = s_account_id;
            const auto existing = std::find_if(state.shelf.books.begin(), state.shelf.books.end(), [&](const auto& book) {
                return book.source == BookSource::kWeReadArticle && book.source_id == info.source_id &&
                       book.source_parent_id == info.source_parent_id;
            });
            if (existing == state.shelf.books.end()) {
                state.shelf.books.push_back(std::move(info));
                state.shelf.selected = static_cast<int>(state.shelf.books.size() - 1);
            } else {
                *existing = std::move(info);
                state.shelf.selected = static_cast<int>(std::distance(state.shelf.books.begin(), existing));
            }
            state.shelf.back_root = BookUiState::Shelf::NavRoot::kWeReadArticles;
            state.shelf.we_read_article_account_id = s_account_id;
            state.shelf.we_read_article_account_title = s_account_title;
            state.shelf.we_read_article_offset = s_next_offset;
            StartReadAsync(reinterpret_cast<void*>(static_cast<intptr_t>(state.shelf.selected)));
        }, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        lv_obj_t* title = lv_label_create(button);
        lv_label_set_text(title, row.article.title.c_str());
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_width(title, LV_PCT(100));
        lv_obj_set_height(title, title_height);
        lv_obj_set_style_text_line_space(title, UiSy(2), 0);
        lv_obj_set_style_text_font(title, article_font, 0);
        lv_obj_set_style_text_color(title, lv_color_black(), 0);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

        char meta[48]{};
        if (row.article.create_time) {
            const time_t timestamp = static_cast<time_t>(row.article.create_time);
            std::tm local{};
            localtime_r(&timestamp, &local);
            std::snprintf(meta, sizeof(meta), "%02d-%02d", local.tm_mon + 1, local.tm_mday);
        }
        lv_obj_t* metadata = lv_label_create(button);
        lv_label_set_text(metadata, meta);
        lv_obj_set_style_text_font(metadata, font, 0);
        lv_obj_set_style_text_color(metadata, lv_color_make(90, 90, 90), 0);
        lv_obj_align(metadata, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        if (row.cached) {
            auto* check = lv_label_create(button);
            lv_label_set_text(check, LV_SYMBOL_OK);
            lv_obj_set_style_text_font(check, LV_FONT_DEFAULT, 0);
            lv_obj_align_to(check, metadata, LV_ALIGN_OUT_RIGHT_MID, UiSx(5), 0);
        }
    }
    if (s_rows.empty() && !s_loading) {
        lv_obj_t* empty = lv_label_create(s_rows_box);
        lv_label_set_text(empty, "还没有文章，点击刷新重试");
        lv_obj_set_style_text_font(empty, font, 0);
    }
}

bool Post(std::unique_ptr<UiMessage> message) {
    auto* raw = message.release();
    if (!ScreenLvAsync(HandleMessage, raw)) {
        delete raw;
        return false;
    }
    return true;
}

void RunArticleListWorker(std::unique_ptr<WorkerArg> arg) {
    ESP_LOGI(kTag, "article list load start account=%s offset=%u", arg->account_id.c_str(),
             static_cast<unsigned>(arg->offset));
    reader::weread::WeReadStore store;
    std::vector<reader::weread::RemoteArticle> cached;
    reader::weread::WeReadService service;
    std::vector<reader::weread::RemoteArticle> remote;
    uint32_t next_offset = arg->offset;
    reader::weread::Error error = reader::weread::Error::kNone;
    if (!service.ListArticles(arg->account_id, arg->offset, remote, next_offset, error)) {
        const bool cache_ok = store.LoadArticles(arg->account_id, cached);
        ESP_LOGW(kTag, "article list load failed account=%s offset=%u error=%d cached=%u",
                 arg->account_id.c_str(), static_cast<unsigned>(arg->offset), static_cast<int>(error),
                 static_cast<unsigned>(cached.size()));
        auto message = std::make_unique<UiMessage>();
        message->generation = arg->generation;
        for (const auto& item : cached) message->rows.push_back({item, IsCached(arg->account_id, item.review_id)});
        message->status = cache_ok && !cached.empty() ? "联网获取失败，已显示缓存：" : "联网获取失败：";
        message->status += reader::weread::ErrorText(error);
        message->authentication_required = error == reader::weread::Error::kSessionExpired ||
                                           error == reader::weread::Error::kLoginRequired;
        message->next_offset = arg->offset;
        message->can_load_more = false;
        Post(std::move(message));
        FinishWorker(arg->generation);
        return;
    }

    store.LoadArticles(arg->account_id, cached);
    auto merged = MergeArticles(cached, remote);
    ESP_LOGI(kTag, "article list load ready account=%s offset=%u remote=%u merged=%u next_offset=%u",
             arg->account_id.c_str(), static_cast<unsigned>(arg->offset), static_cast<unsigned>(remote.size()),
             static_cast<unsigned>(merged.size()), static_cast<unsigned>(next_offset));
    if (!store.SaveArticles(arg->account_id, merged)) {
        ESP_LOGW(kTag, "could not persist article index");
    }
    auto message = std::make_unique<UiMessage>();
    message->generation = arg->generation;
    for (const auto& item : remote) message->rows.push_back({item, IsCached(arg->account_id, item.review_id)});
    message->next_offset = next_offset;
    message->can_load_more = next_offset > arg->offset && !remote.empty();
    message->append = arg->offset != 0;
    Post(std::move(message));
    FinishWorker(arg->generation);
}

void ArticleListWorker(void* raw) {
    RunArticleListWorker(std::unique_ptr<WorkerArg>(static_cast<WorkerArg*>(raw)));
    vTaskDeleteWithCaps(nullptr);
}

void StartWorker(uint32_t offset) {
    const uint32_t generation = s_generation.load(std::memory_order_acquire);
    if (s_active_worker_generation.load(std::memory_order_acquire) == generation &&
        s_worker_alive.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    s_active_worker_generation.store(generation, std::memory_order_release);
    s_worker_alive.store(true, std::memory_order_release);
    auto arg = std::make_unique<WorkerArg>();
    arg->generation = generation;
    arg->offset = offset;
    arg->account_id = s_account_id;
    if (s_refresh_button) lv_obj_add_state(s_refresh_button, LV_STATE_DISABLED);
    lv_obj_add_state(s_more_button, LV_STATE_DISABLED);
    s_loading = true;
    SetListError({});
    lv_label_set_text(s_page_label, offset == 0 ? "联网刷新中…" : "加载更多中…");
    lv_obj_add_state(s_prev, LV_STATE_DISABLED);
    lv_obj_add_state(s_next, LV_STATE_DISABLED);
    if (FirmwareCreateTask(ArticleListWorker, "weread_articles", kListWorkerStack, arg.get(),
                           tskIDLE_PRIORITY + 2, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        FinishWorker(generation);
        s_loading = false;
        s_error = "无法启动文章列表任务，请点击刷新";
        SetListError(s_error);
        RenderPage();
        if (s_refresh_button) lv_obj_clear_state(s_refresh_button, LV_STATE_DISABLED);
        return;
    }
    arg.release();
}

void OnRefresh(lv_event_t*) {
    if (!s_has_local_session) {
        ScreenLoadReplace(CreateArticleLoginScreen());
        return;
    }
    StartWorker(0);
}
void OnBack(lv_event_t*) {
    s_rows.clear();
    ScreenLoadReplace(CreateWeReadShelfScreen());
}

void ScrollArticles(int direction) {
    if (!s_root || s_loading) return;
    if (direction < 0 && s_first > 0) s_first -= s_page_size;
    else if (direction > 0 && s_first + s_page_size < s_rows.size()) s_first += s_page_size;
    else if (direction > 0 && s_can_load_more) { StartWorker(s_next_offset); return; }
    else return;
    RenderPage();
}

bool OnVkKey(const char* key_name) {
    if (!key_name) return false;
    if (std::strcmp(key_name, "vk_prev") == 0) {
        ScrollArticles(-1);
        return true;
    }
    if (std::strcmp(key_name, "vk_next") == 0) {
        ScrollArticles(1);
        return true;
    }
    if (std::strcmp(key_name, "vk_home") == 0) {
        OnBack(nullptr);
        return true;
    }
    return false;
}

void OnScreenDeleted(lv_event_t* event) {
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    uint32_t expected = generation;
    if (s_generation.compare_exchange_strong(expected, generation + 1, std::memory_order_acq_rel)) {
        s_root = nullptr;
        s_rows_box = nullptr;
        s_status = nullptr;
        s_next = s_prev = s_page_label = nullptr;
        s_refresh_button = s_more_button = nullptr;
    }
}

lv_obj_t* CreateScreen(const std::string& account_id, const std::string& account_title, bool restore) {
    restore = restore && s_account_id == account_id && !s_rows.empty();
    const bool has_local_session = reader::weread::WeReadService{}.IsLoggedIn();
    s_has_local_session = has_local_session;
    const std::string display_title = (account_title.empty() ? "公众号文章" : account_title) +
                                      (has_local_session ? "（已登录）" : "（未登录）");
    s_account_id = account_id;
    s_account_title = account_title;
    auto& app = Book_State();
    app.shelf.we_read_article_account_id = account_id;
    app.shelf.we_read_article_account_title = account_title;
    const uint32_t generation = s_generation.fetch_add(1, std::memory_order_acq_rel) + 1;

    const lv_font_t* title_font = fontpack_lv_font_get(30, 4);
    const lv_font_t* body_font = fontpack_lv_font_ui();
    if (!body_font) body_font = LV_FONT_DEFAULT;
    if (!title_font) title_font = body_font;

    lv_obj_t* root = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, OnScreenDeleted, LV_EVENT_DELETE,
                        reinterpret_cast<void*>(static_cast<uintptr_t>(generation)));
    VkKeyScreenDesc key_desc{};
    key_desc.on_key = OnVkKey;
    VkKey_AttachScreen(root, "weread_articles", key_desc);
    const auto status_bar = ScreenCreateStatusBar(root);

    const lv_coord_t margin = UiSx(14);
    lv_obj_t* header = lv_obj_create(root);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_HOR_RES - 2 * margin, UiSy(64));
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, status_bar.height + UiSy(4));
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(header, UiSx(8), 0);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* title = lv_label_create(header);
    lv_label_set_text(title, display_title.c_str());
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, 0);
    lv_obj_set_flex_grow(title, 1);
    lv_obj_set_style_text_font(title, title_font, 0);
    lv_obj_set_style_text_color(title, lv_color_black(), 0);

    auto make_button = [&](lv_obj_t* parent, const char* text, lv_coord_t width, lv_align_t alignment,
                           lv_coord_t x, lv_event_cb_t callback) {
        auto* button = lv_button_create(parent);
        lv_obj_set_size(button, width, UiSy(42));
        lv_obj_align(button, alignment, x, 0);
        lv_obj_set_style_bg_color(button, lv_color_black(), 0);
        HapticAttachClick(button);
        lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, nullptr);
        auto* label = lv_label_create(button);
        lv_label_set_text(label, text);
        lv_obj_set_style_text_font(label, body_font, 0);
        lv_obj_set_style_text_color(label, lv_color_white(), 0);
        lv_obj_center(label);
        return button;
    };
    s_more_button = make_button(header, "加载更多", UiSx(120), LV_ALIGN_RIGHT_MID, 0,
                                [](lv_event_t*) {
                                    if (!s_loading && s_can_load_more) StartWorker(s_next_offset);
                                });

    lv_obj_set_style_bg_color(s_more_button, lv_color_white(), 0);
    lv_obj_set_style_border_width(s_more_button, 1, 0);
    lv_obj_set_style_border_color(s_more_button, lv_color_black(), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_more_button, 0), lv_color_black(), 0);
    lv_obj_add_flag(s_more_button, LV_OBJ_FLAG_HIDDEN);
    s_refresh_button = make_button(header, has_local_session ? "刷新" : "登录微信读书",
                                   has_local_session ? UiSx(82) : UiSx(124), LV_ALIGN_RIGHT_MID, 0, OnRefresh);

    const lv_coord_t content_top = status_bar.height + UiSy(70);
    lv_obj_t* content = lv_obj_create(root);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, LV_HOR_RES - 2 * margin, LV_VER_RES - content_top - UiSy(4));
    lv_obj_align(content, LV_ALIGN_TOP_MID, 0, content_top);
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, UiSy(4), 0);

    s_rows_box = lv_obj_create(content);
    lv_obj_set_size(s_rows_box, LV_PCT(100), 0);
    lv_obj_set_flex_grow(s_rows_box, 1);
    lv_obj_set_style_bg_opa(s_rows_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_rows_box, 0, 0);
    lv_obj_set_style_pad_all(s_rows_box, 0, 0);
    lv_obj_set_style_pad_row(s_rows_box, UiSy(5), 0);
    lv_obj_set_flex_flow(s_rows_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_rows_box, LV_SCROLLBAR_MODE_AUTO);

    lv_obj_remove_flag(s_rows_box, LV_OBJ_FLAG_SCROLLABLE);
    s_status = lv_label_create(content);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_pad_ver(s_status, UiSy(4), 0);
    lv_obj_set_style_text_font(s_status, body_font, 0);
    lv_obj_set_style_text_color(s_status, lv_color_black(), 0);
    lv_obj_set_style_pad_left(s_status, UiSx(6), 0);
    lv_obj_set_size(s_status, LV_PCT(100), LV_SIZE_CONTENT);

    auto* footer = lv_obj_create(content);
    lv_obj_remove_style_all(footer);
    lv_obj_set_size(footer, LV_PCT(100), UiSy(50));
    lv_obj_remove_flag(footer, LV_OBJ_FLAG_SCROLLABLE);
    s_prev = make_button(footer, "上一页", UiSx(108), LV_ALIGN_LEFT_MID, 0, [](lv_event_t*) { ScrollArticles(-1); });
    s_next = make_button(footer, "下一页", UiSx(108), LV_ALIGN_RIGHT_MID, 0, [](lv_event_t*) { ScrollArticles(1); });
    s_page_label = lv_label_create(footer);
    lv_label_set_text(s_page_label, "第 1 页");
    lv_obj_set_style_text_font(s_page_label, body_font, 0);
    lv_obj_center(s_page_label);

    s_root = root;
    app.shelf.back_root = BookUiState::Shelf::NavRoot::kWeReadArticles;
    s_loading = false;
    if (restore) {
        for (size_t i = 0; i < s_rows.size(); ++i) {
            if (s_rows[i].article.review_id == s_selected_id) {
                s_rows[i].cached = IsCached(s_account_id, s_selected_id);
                s_first = i;
                break;
            }
        }
        SetListError(s_error);
        RenderPage();
    } else {
        s_rows.clear();
        s_first = s_next_offset = 0;
        s_can_load_more = false;
        s_selected_id.clear();
        s_error.clear();
        if (has_local_session) {
            StartWorker(0);
        } else {
            s_error = "请登录微信读书后刷新文章列表";
            SetListError(s_error);
            RenderPage();
        }
    }
    return root;
}
}  // namespace

lv_obj_t* CreateWeReadArticlesScreen(const char* account_id, const char* account_title) {
    return CreateScreen(account_id ? account_id : "", account_title ? account_title : "公众号", false);
}

lv_obj_t* CreateWeReadArticlesScreenFromState() {
    const auto& shelf = Book_State().shelf;
    return CreateScreen(shelf.we_read_article_account_id, shelf.we_read_article_account_title, true);
}

lv_obj_t* CreateWeReadArticlesScreenAfterLogin() {
    const auto& shelf = Book_State().shelf;
    return CreateScreen(shelf.we_read_article_account_id, shelf.we_read_article_account_title, false);
}
