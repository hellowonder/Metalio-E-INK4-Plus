#include "stock_screen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "assets/lang_config.h"
#include "business/stocks/stock_service.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_page_repeat.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"

namespace {
constexpr const char* kScreenId = "stocks";
constexpr int kMarketCount = 3;
enum class SortMode { ConfigOrder, GainFirst, LossFirst };

struct StockUi {
    lv_obj_t* screen = nullptr;
    lv_obj_t* market_buttons[kMarketCount] = {};
    lv_obj_t* market_labels[kMarketCount] = {};
    lv_obj_t* sort_button = nullptr;
    lv_obj_t* sort_label = nullptr;
    lv_obj_t* refresh_button = nullptr;
    lv_obj_t* refresh_label = nullptr;
    lv_obj_t* status = nullptr;
    lv_obj_t* body = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* page = nullptr;
};

StockUi s_ui;
UiPageLifecycle s_page;
StockRequest s_request;
std::vector<StockQuote> s_quotes;
std::string s_error;
bool s_alive = false;
int s_market = 0; // 0=A, 1=HK, 2=US
int s_page_index = 0;
int s_rows_per_page = 1;
SortMode s_sort = SortMode::ConfigOrder;
size_t s_corrected_lines = 0;
size_t s_skipped_lines = 0;
std::string s_fetch_time;

const lv_font_t* Font() { return UiFont(); }

void SetLabel(lv_obj_t* label, const char* text) {
    if (label && lv_obj_is_valid(label)) lv_label_set_text(label, text ? text : "");
}

lv_obj_t* MakeButton(lv_obj_t* parent, const char* text, int width, lv_event_cb_t callback, void* user_data = nullptr) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, width, std::max<int>(UiSy(42), Font()->line_height + UiSy(10)));
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, UiColorBackground(), 0);
    lv_obj_set_style_border_color(button, UiColorForeground(), 0);
    lv_obj_set_style_border_width(button, UiSx(2), 0);
    lv_obj_set_style_radius(button, UiSx(6), 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, user_data);
    HapticAttachClick(button);
    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text ? text : "");
    lv_obj_set_style_text_font(label, Font(), 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_center(label);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return button;
}

bool MatchesMarket(const StockQuote& quote) {
    if (s_market == 0) return quote.market == StockMarket::A;
    if (s_market == 1) return quote.market == StockMarket::HK;
    return quote.market == StockMarket::US;
}

std::vector<size_t> VisibleQuotes() {
    std::vector<size_t> indices;
    for (size_t i = 0; i < s_quotes.size(); ++i) if (MatchesMarket(s_quotes[i])) indices.push_back(i);
    if (s_sort != SortMode::ConfigOrder) {
        std::stable_sort(indices.begin(), indices.end(), [](size_t lhs, size_t rhs) {
            const auto& a = s_quotes[lhs];
            const auto& b = s_quotes[rhs];
            if (a.available != b.available) return a.available;
            if (!a.available) return false;
            return s_sort == SortMode::GainFirst ? a.change_percent > b.change_percent
                                                  : a.change_percent < b.change_percent;
        });
    }
    return indices;
}

int PageCount(const std::vector<size_t>& indices) {
    return std::max(1, static_cast<int>((indices.size() + s_rows_per_page - 1) / s_rows_per_page));
}

lv_coord_t RowHeight() {
    return std::max<lv_coord_t>(UiSy(56), Font()->line_height + UiSy(12));
}

void UpdateRowsPerPage() {
    if (!s_ui.body || !s_ui.list) return;
    lv_obj_update_layout(s_ui.body);
    const int available = lv_obj_get_content_height(s_ui.list);
    const int row_and_gap = static_cast<int>(RowHeight() + UiSy(3));
    const int row_count = (available + static_cast<int>(UiSy(3))) / std::max(1, row_and_gap);
    s_rows_per_page = std::max(1, row_count);
}

void RefreshMarketButtons() {
    static const char* labels[kMarketCount] = {LangString_STOCKS_MARKET_A, LangString_STOCKS_MARKET_HK,
                                                LangString_STOCKS_MARKET_US};
    for (int i = 0; i < kMarketCount; ++i) {
        auto* button = s_ui.market_buttons[i];
        if (!button || !lv_obj_is_valid(button)) continue;
        const bool selected = i == s_market;
        lv_obj_set_style_bg_color(button, selected ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_border_color(button, UiColorForeground(), 0);
        lv_obj_set_style_text_color(s_ui.market_labels[i], selected ? UiColorBackground() : UiColorForeground(), 0);
        SetLabel(s_ui.market_labels[i], labels[i]);
    }
}

void Render();

void OnMarketClicked(lv_event_t* event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED || !s_alive) return;
    s_market = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
    s_page_index = 0;
    Render();
}

void CycleSort() {
    if (!s_alive) return;
    if (s_sort == SortMode::ConfigOrder) s_sort = SortMode::GainFirst;
    else if (s_sort == SortMode::GainFirst) s_sort = SortMode::LossFirst;
    else s_sort = SortMode::ConfigOrder;
    s_page_index = 0;
    Render();
}

void OnSortClicked(lv_event_t*) {
    if (!s_alive) return;
    CycleSort();
}

bool OnVolumeKey(bool volume_up, bool) {
    if (!s_alive) return false;
    s_sort = volume_up ? SortMode::GainFirst : SortMode::LossFirst;
    s_page_index = 0;
    Render();
    return true;
}

bool OnHorizontalSwipe(bool swipe_left) {
    if (!s_alive) return false;
    s_market = (s_market + (swipe_left ? 1 : kMarketCount - 1)) % kMarketCount;
    s_page_index = 0;
    Render();
    return true;
}

void SubmitRefresh();

void OnRefreshClicked(lv_event_t*) {
    if (s_alive) SubmitRefresh();
}

bool ChangePage(int delta) {
    if (!s_alive || delta == 0) return false;
    const int last = PageCount(VisibleQuotes()) - 1;
    const int next = std::clamp(s_page_index + delta, 0, last);
    if (next == s_page_index) return false;
    s_page_index = next;
    Render();
    return true;
}

bool RepeatPageStep(int delta) {
    const bool changed = ChangePage(delta);
    return changed && (delta < 0 ? s_page_index > 0 : s_page_index + 1 < PageCount(VisibleQuotes()));
}

bool OnPageKey(const char* key, bool long_press) {
    if (!s_alive || key == nullptr) return false;
    const int delta = std::strcmp(key, "vk_prev") == 0 ? -1 : std::strcmp(key, "vk_next") == 0 ? 1 : 0;
    if (delta == 0) return false;
    if (long_press) VkPageRepeatTryStart(key, RepeatPageStep);
    else ChangePage(delta);
    return true; // consume at the page boundary too; volume keys must not adjust audio here
}

bool OnPageLongPress(const char* key) {
    return s_alive && VkPageRepeatTryStart(key, RepeatPageStep);
}

bool OnPagePressUp(const char* key) {
    return VkPageRepeatOnPressUp(key);
}

bool VolumeKeysTurnPages() {
    return s_alive;
}

void OnVerticalPageGesture(lv_event_t* event) {
    auto* indev = lv_indev_active();
    if (!s_alive || !indev) return;
    const lv_dir_t direction = lv_indev_get_gesture_dir(indev);
    if (direction != LV_DIR_TOP && direction != LV_DIR_BOTTOM) return;
    lv_event_stop_bubbling(event);
    lv_indev_wait_release(indev);
    ChangePage(direction == LV_DIR_TOP ? 1 : -1);
}

void Render() {
    if (!s_alive || !s_ui.list) return;
    UpdateRowsPerPage();
    RefreshMarketButtons();
    SetLabel(s_ui.sort_label, s_sort == SortMode::ConfigOrder ? LangString_STOCKS_SORT_ORDER :
                           s_sort == SortMode::GainFirst ? LangString_STOCKS_SORT_GAIN : LangString_STOCKS_SORT_LOSS);
    SetLabel(s_ui.refresh_label, LangString_STOCKS_REFRESH);
    lv_obj_clean(s_ui.list);

    if (!s_error.empty() && s_quotes.empty()) {
        lv_obj_t* empty = lv_label_create(s_ui.list);
        std::string msg = s_error + "\n\n" + LangString_STOCKS_CONFIG_ERROR;
        if (s_corrected_lines || s_skipped_lines) {
            char warnings[96];
            std::snprintf(warnings, sizeof(warnings), LangString_STOCKS_CONFIG_WARNINGS_FMT,
                          static_cast<unsigned>(s_corrected_lines), static_cast<unsigned>(s_skipped_lines));
            msg += "\n";
            msg += warnings;
        }
        lv_label_set_text(empty, msg.c_str());
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(empty, lv_pct(100));
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(empty, Font(), 0);
        lv_obj_center(empty);
    } else {
        const auto indices = VisibleQuotes();
        const int pages = PageCount(indices);
        s_page_index = std::clamp(s_page_index, 0, pages - 1);
        const size_t first = static_cast<size_t>(s_page_index * s_rows_per_page);
        const size_t last = std::min(indices.size(), first + s_rows_per_page);
        if (indices.empty()) {
            lv_obj_t* empty = lv_label_create(s_ui.list);
            lv_label_set_text(empty, "--");
            lv_obj_center(empty);
        }
        for (size_t n = first; n < last; ++n) {
            const auto& quote = s_quotes[indices[n]];
            lv_obj_t* row = lv_obj_create(s_ui.list);
            lv_obj_remove_style_all(row);
            lv_obj_set_width(row, lv_pct(100));
            lv_obj_set_height(row, RowHeight());
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(row, UiSy(1), 0);
            lv_obj_set_style_border_color(row, UiColorForeground(), 0);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_hor(row, UiSx(8), 0);

            lv_obj_t* name = lv_label_create(row);
            lv_obj_set_width(name, lv_pct(44));
            lv_label_set_text(name, quote.name.c_str());
            lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(name, Font(), 0);
            lv_obj_set_style_text_color(name, UiColorForeground(), 0);
            lv_obj_t* price = lv_label_create(row);
            lv_obj_set_width(price, lv_pct(27));
            char price_text[32];
            if (quote.available)
                std::snprintf(price_text, sizeof(price_text), quote.market == StockMarket::HK ? "%.3f" : "%.2f",
                              quote.price);
            else
                std::snprintf(price_text, sizeof(price_text), "--");
            lv_label_set_text(price, price_text);
            lv_obj_set_style_text_align(price, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_font(price, Font(), 0);
            lv_obj_set_style_text_color(price, UiColorForeground(), 0);
            lv_obj_t* change = lv_label_create(row);
            lv_obj_set_width(change, lv_pct(25));
            char change_text[48];
            if (quote.available) std::snprintf(change_text, sizeof(change_text), "%+.2f%%", quote.change_percent);
            else std::snprintf(change_text, sizeof(change_text), "--");
            lv_label_set_text(change, change_text);
            lv_obj_set_style_text_align(change, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_font(change, Font(), 0);
            lv_obj_set_style_text_color(change, UiColorForeground(), 0);
        }
    }

    char page_text[32];
    const auto indices = VisibleQuotes();
    std::snprintf(page_text, sizeof(page_text), "%d / %d", s_page_index + 1, PageCount(indices));
    SetLabel(s_ui.page, page_text);
}

void SubmitRefresh() {
    if (!s_alive || (s_request && !s_request->completed.load(std::memory_order_acquire))) return;
    s_request = StockSubmitRefresh();
    if (!s_request) {
        SetLabel(s_ui.status, "行情请求正在进行，请稍候");
        return;
    }
    SetLabel(s_ui.status, LangString_STOCKS_REFRESHING);
}

void Poll() {
    if (!s_alive || !s_request || !s_request->completed.load(std::memory_order_acquire)) return;
    s_quotes = std::move(s_request->quotes);
    s_error = std::move(s_request->error);
    s_fetch_time = std::move(s_request->fetch_time);
    s_corrected_lines = s_request->corrected_lines;
    s_skipped_lines = s_request->skipped_lines;
    s_request.reset();
    s_page_index = 0;
    std::string status = s_error.empty() ? LangString_STOCKS_UPDATED : s_error;
    if (!s_fetch_time.empty()) {
        char fetched_at[48];
        std::snprintf(fetched_at, sizeof(fetched_at), LangString_STOCKS_FETCHED_AT_FMT, s_fetch_time.c_str());
        status += " · ";
        status += fetched_at;
    }
    if (s_corrected_lines || s_skipped_lines) {
        char warnings[96];
        std::snprintf(warnings, sizeof(warnings), LangString_STOCKS_CONFIG_WARNINGS_FMT,
                      static_cast<unsigned>(s_corrected_lines), static_cast<unsigned>(s_skipped_lines));
        status += " · ";
        status += warnings;
    }
    SetLabel(s_ui.status, status.c_str());
    Render();
}

void Leave() {
    s_alive = false;
    s_request.reset();
    s_page.Unbind();
    s_ui = {};
    s_quotes.clear();
    s_error.clear();
    s_corrected_lines = 0;
    s_skipped_lines = 0;
    s_fetch_time.clear();
}

bool OnKey(const char* key) {
    if (!s_alive || key == nullptr) return false;
    const auto indices = VisibleQuotes();
    const int last = PageCount(indices) - 1;
    if (std::strcmp(key, "vk_prev") == 0 && s_page_index > 0) {
        --s_page_index;
        Render();
        return true;
    }
    if (std::strcmp(key, "vk_next") == 0 && s_page_index < last) {
        ++s_page_index;
        Render();
        return true;
    }
    return false;
}
} // namespace

lv_obj_t* StockScreen::Create() {
    s_page.Unbind();
    s_ui = {};
    s_request.reset();
    s_quotes.clear();
    s_error.clear();
    s_corrected_lines = 0;
    s_skipped_lines = 0;
    s_fetch_time.clear();
    s_market = 0;
    s_page_index = 0;
    s_sort = SortMode::ConfigOrder;
    s_rows_per_page = 1;
    s_alive = true;

    ScreenSetIsHome(false);
    lv_obj_t* screen = lv_obj_create(nullptr);
    s_ui.screen = screen;
    lv_obj_set_style_bg_color(screen, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(screen, Font(), 0);
    lv_obj_set_style_text_color(screen, UiColorForeground(), 0);
    const EpdStatusBar status_bar = ScreenCreateStatusBar(screen);

    lv_obj_t* body = lv_obj_create(screen);
    s_ui.body = body;
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, LV_HOR_RES, LV_VER_RES - status_bar.height);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, status_bar.height);
    lv_obj_set_style_pad_hor(body, UiSx(10), 0);
    lv_obj_set_style_pad_top(body, UiSy(8), 0);
    lv_obj_set_style_pad_bottom(body, UiSy(4), 0);
    lv_obj_set_style_pad_row(body, UiSy(8), 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(body, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | kTouchUiPagedVerticalDrag));
    lv_obj_clear_flag(body, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_add_event_cb(body, OnVerticalPageGesture, LV_EVENT_GESTURE, nullptr);

    lv_obj_t* toolbar = lv_obj_create(body);
    lv_obj_remove_style_all(toolbar);
    lv_obj_set_width(toolbar, lv_pct(100));
    lv_obj_set_height(toolbar, UiSy(48));
    lv_obj_set_flex_flow(toolbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(toolbar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    const int button_width = (LV_HOR_RES - UiSx(60)) / 5;
    const char* market_labels[kMarketCount] = {LangString_STOCKS_MARKET_A, LangString_STOCKS_MARKET_HK,
                                                LangString_STOCKS_MARKET_US};
    for (int i = 0; i < kMarketCount; ++i) {
        auto* button = MakeButton(toolbar, market_labels[i], button_width,
                                  OnMarketClicked, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        s_ui.market_buttons[i] = button;
        s_ui.market_labels[i] = lv_obj_get_child(button, 0);
    }

    s_ui.sort_button = MakeButton(toolbar, LangString_STOCKS_SORT_ORDER, button_width, OnSortClicked);
    s_ui.sort_label = lv_obj_get_child(s_ui.sort_button, 0);
    s_ui.refresh_button = MakeButton(toolbar, LangString_STOCKS_REFRESH, button_width, OnRefreshClicked);
    s_ui.refresh_label = lv_obj_get_child(s_ui.refresh_button, 0);

    s_ui.status = lv_label_create(body);
    lv_obj_set_width(s_ui.status, lv_pct(100));
    lv_obj_set_height(s_ui.status, UiSy(32));
    lv_obj_set_style_text_font(s_ui.status, Font(), 0);
    lv_obj_set_style_text_color(s_ui.status, UiColorForeground(), 0);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_DOT);
    lv_obj_clear_flag(s_ui.status, LV_OBJ_FLAG_CLICKABLE);

    s_ui.list = lv_obj_create(body);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_width(s_ui.list, lv_pct(100));
    lv_obj_set_flex_grow(s_ui.list, 1);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ui.list, UiSy(3), 0);
    lv_obj_clear_flag(s_ui.list, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.page = lv_label_create(body);
    lv_obj_set_width(s_ui.page, lv_pct(100));
    lv_obj_set_height(s_ui.page, UiSy(30));
    lv_obj_set_style_text_font(s_ui.page, Font(), 0);
    lv_obj_set_style_text_color(s_ui.page, UiColorForeground(), 0);
    lv_obj_set_style_text_align(s_ui.page, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(s_ui.page, LV_OBJ_FLAG_CLICKABLE);

    SetLabel(s_ui.status, LangString_STOCKS_REFRESHING);
    SetLabel(s_ui.page, "1 / 1");
    VkKeyScreenDesc keys{StockScreen::Create, OnKey};
    keys.on_key_long_press = OnPageLongPress;
    keys.on_key_press_up = OnPagePressUp;
    keys.volume_keys_turn_pages = VolumeKeysTurnPages;
    keys.on_page_key = OnPageKey;
    keys.on_volume_key = OnVolumeKey;
    keys.on_horizontal_swipe = OnHorizontalSwipe;
    VkKey_AttachScreen(screen, kScreenId, keys);
    s_page.Bind(screen, {Poll, nullptr, Leave, 150});
    lv_obj_update_layout(body);
    UpdateRowsPerPage();
    Render();
    SubmitRefresh();
    return screen;
}
