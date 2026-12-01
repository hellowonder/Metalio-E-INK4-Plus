#include "weread_reader_adapter.h"

#include "board.h"
#include "sd_access.h"
#include "business/reader/epub_document.h"
#include "weread_store.h"
#include "infra/tasks/task_create.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>

namespace reader::weread {
namespace {
constexpr char kTag[] = "WeRead";

struct ReaderState {
    RemoteBook book;
    std::shared_ptr<ProgressContext> context;
    RemoteProgress remote_progress;
    bool remote_progress_loaded = false;
    uint32_t reading_seconds_start = 0;
    uint32_t session_id = 0;
    uint32_t reported_reading_seconds = 0;
    bool progress_readback_done = false;
    bool remote_apply_pending = false;
    bool remote_apply_done = false;
};

struct ProgressReport {
    std::shared_ptr<ReaderState> state;
    int chapter_index = 0;
    int page_index = 0;
    int page_count = 1;
    uint32_t chapter_offset = 0;
    int percent = 0;
    uint32_t reading_seconds_total = 0;
    std::string summary;
};

std::mutex state_mutex;
std::shared_ptr<ReaderState> active_state;
std::mutex report_mutex;
std::optional<ProgressReport> pending_report;
bool report_worker_running = false;

void ReportWorker(void*) {
    for (;;) {
        std::optional<ProgressReport> report;
        {
            std::lock_guard<std::mutex> lock(report_mutex);
            report.swap(pending_report);
            if (!report) {
                report_worker_running = false;
                break;
            }
        }
        Error error = Error::kNone;
        WeReadService service;
        const uint32_t reading_seconds_delta = report->reading_seconds_total >=
                                                      report->state->reported_reading_seconds
                                                  ? report->reading_seconds_total -
                                                        report->state->reported_reading_seconds
                                                  : 0;
        if (report->state->context && service.ReportProgress(
                report->state->book.book_id, *report->state->context,
                report->chapter_index, report->chapter_offset, report->percent,
                reading_seconds_delta, report->summary, error)) {
            report->state->reported_reading_seconds = report->reading_seconds_total;
            ESP_LOGI(kTag, "progress upload complete book=%s chapter=%d progress=%d offset=%u rt=%u session=%u",
                     report->state->book.book_id.c_str(), report->chapter_index, report->percent,
                     static_cast<unsigned>(report->chapter_offset), static_cast<unsigned>(reading_seconds_delta),
                     static_cast<unsigned>(report->state->session_id));
            if (!report->state->progress_readback_done && !report->state->context->chapter_uids.empty()) {
                report->state->progress_readback_done = true;
                // 服务端接受写请求不一定代表其他客户端已能读到该位置；每次阅读会话读回一次核验。
                vTaskDelay(pdMS_TO_TICKS(800));
                RemoteProgress remote;
                Error read_error = Error::kNone;
                if (service.GetProgress(report->state->book.book_id, remote, read_error)) {
                    const auto expected_index = std::clamp(
                        report->chapter_index, 0,
                        static_cast<int>(report->state->context->chapter_uids.size()) - 1);
                    const auto& expected_uid = report->state->context->chapter_uids[expected_index];
                    const bool chapter_matches = !remote.chapter_uid.empty() && remote.chapter_uid == expected_uid;
                    ESP_LOGI(kTag, "progress read-back book=%s has_position=%d progress=%.1f chapter=%s offset=%u update_time=%llu expected_chapter=%s expected_offset=%u expected_progress=%d chapter_match=%d",
                             report->state->book.book_id.c_str(), remote.has_position ? 1 : 0,
                             remote.fraction * 100.0f, remote.chapter_uid.c_str(),
                             static_cast<unsigned>(remote.chapter_offset),
                             static_cast<unsigned long long>(remote.update_time), expected_uid.c_str(),
                             static_cast<unsigned>(report->chapter_offset), report->percent,
                             chapter_matches ? 1 : 0);
                } else {
                    ESP_LOGW(kTag, "progress read-back failed book=%s error=%d",
                             report->state->book.book_id.c_str(), static_cast<int>(read_error));
                }
            }
        } else {
            ESP_LOGW(kTag, "progress upload failed book=%s chapter=%d progress=%d offset=%u rt=%u error=%d",
                     report->state->book.book_id.c_str(), report->chapter_index, report->percent,
                     static_cast<unsigned>(report->chapter_offset), static_cast<unsigned>(reading_seconds_delta),
                     static_cast<int>(error));
        }
    }
    ESP_LOGI(kTag, "progress worker stopped stack_hwm=%u bytes",
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    vTaskDeleteWithCaps(nullptr);
}

void QueueReport(ProgressReport report) {
    std::lock_guard<std::mutex> lock(report_mutex);
    const bool coalesced = pending_report.has_value();
    pending_report = std::move(report);
    ESP_LOGI(kTag, "progress snapshot queued book=%s chapter=%d page=%d/%d progress=%d offset=%u coalesced=%d",
             pending_report->state->book.book_id.c_str(), pending_report->chapter_index,
             pending_report->page_index + 1, pending_report->page_count, pending_report->percent,
             static_cast<unsigned>(pending_report->chapter_offset), coalesced ? 1 : 0);
    if (report_worker_running) return;
    report_worker_running = true;
    if (FirmwareCreateTask(ReportWorker, "weread_progress", 16 * 1024, nullptr, 3, nullptr,
                           tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        report_worker_running = false;
        pending_report.reset();
        ESP_LOGW(kTag, "could not start progress report worker");
    }
}

std::shared_ptr<ReaderState> ActiveState(const BookInfo& info) {
    std::lock_guard<std::mutex> lock(state_mutex);
    if (active_state && info.source == BookSource::kWeRead && active_state->book.book_id == info.source_id)
        return active_state;
    return {};
}

bool RemoteIsNewer(const RemoteProgress& remote, const BookSession& session) {
    if (!remote.has_position) return false;
    const auto local_time = static_cast<uint64_t>(BookSession::SavedReadingPositionTime(session.Info().path.c_str()));
    uint64_t remote_time = remote.update_time;
    if (remote_time > 100000000000ULL) remote_time /= 1000;
    return local_time == 0 || (remote_time != 0 && remote_time > local_time);
}

}  // namespace

Error PrepareReaderBook(BookInfo& info, PrepareProgressFn progress, void* user) {
    if (info.source != BookSource::kWeRead || info.source_id.empty()) return Error::kInvalidBook;
    const auto report = [&](int pct, const char* message) {
        if (progress) progress(pct, message, user);
    };
    WeReadStore store;
    std::vector<RemoteBook> shelf;
    RemoteBook book;
    book.book_id = info.source_id;
    book.title = info.title;
    if (store.LoadShelf(shelf)) {
        const auto it = std::find_if(shelf.begin(), shelf.end(), [&](const auto& item) {
            return item.book_id == info.source_id;
        });
        if (it != shelf.end()) {
            book = *it;
        }
    }
    // 最近阅读记录保存了上次实际打开的 EPUB 路径。书名更新或从书架移除后，
    // 这个路径仍可能有效，因此优先检查它；失效时再回退到按当前书籍元数据生成的路径。
    std::string path = info.path.empty() ? store.LocalEpubPath(book) : info.path;
    if (path.empty()) return Error::kInvalidBook;
    report(3, "正在检查本地 EPUB");

    auto is_valid_cached_epub = [](const std::string& candidate) {
        if (candidate.empty()) return false;
        SdAccessTransaction access;
        if (!access) return false;
        struct stat st {};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            EpubDocument epub;
            return epub.Open(candidate.c_str(), false) && epub.SpineCount() > 0;
        }
        return false;
    };
    bool cached_valid = is_valid_cached_epub(path);
    if (!cached_valid && path != store.LocalEpubPath(book)) {
        path = store.LocalEpubPath(book);
        if (path.empty()) return Error::kInvalidBook;
        cached_valid = is_valid_cached_epub(path);
    }
    if (!cached_valid) {
        SdAccessTransaction access;
        if (!access) return Error::kStorage;
    }
    if (!cached_valid) {
        report(8, "正在下载微信读书内容");
        WeReadService service;
        const std::pair<PrepareProgressFn, void*> progress_context{progress, user};
        const Error error = service.DownloadBook(book, [](int pct, void* opaque) {
            auto* state = static_cast<std::pair<PrepareProgressFn, void*>*>(opaque);
            if (state->first) state->first(8 + std::clamp(pct, 0, 100) * 42 / 100, "正在下载微信读书内容", state->second);
        }, const_cast<std::pair<PrepareProgressFn, void*>*>(&progress_context));
        if (error != Error::kNone) {
            ESP_LOGW(kTag, "reader preparation download failed book=%s error=%d",
                     info.source_id.c_str(), static_cast<int>(error));
            return error;
        }
        path = store.LocalEpubPath(book);
        report(52, "下载完成，正在准备阅读进度同步");
    } else {
        ESP_LOGI(kTag, "opening cached EPUB book=%s", info.source_id.c_str());
        report(52, "本地 EPUB 缓存有效");
    }

    info.path = path;
    info.format = BookFormat::kEpub;
    info.title = book.title.empty() ? info.title : book.title;
    info.author = book.author.empty() ? info.author : book.author;
    auto state = std::make_shared<ReaderState>();
    state->book = std::move(book);
    static std::atomic<uint32_t> next_session_id{1};
    state->session_id = next_session_id.fetch_add(1, std::memory_order_relaxed);

    WeReadService service;
    if (service.IsLoggedIn()) {
        report(62, "正在准备微信读书进度同步");
        ProgressContext context;
        Error error = Error::kNone;
        if (service.LoadProgressContext(info.source_id, context, error))
            state->context = std::make_shared<ProgressContext>(std::move(context));
        else
            ESP_LOGW(kTag, "progress context unavailable book=%s error=%d", info.source_id.c_str(), static_cast<int>(error));
        report(72, "正在读取微信读书远端进度");
        error = Error::kNone;
        state->remote_progress_loaded = service.GetProgress(info.source_id, state->remote_progress, error);
        if (!state->remote_progress_loaded && error != Error::kNone)
            ESP_LOGW(kTag, "remote progress unavailable book=%s error=%d", info.source_id.c_str(), static_cast<int>(error));
    } else {
        ESP_LOGI(kTag, "WeRead not logged in; remote progress sync skipped book=%s", info.source_id.c_str());
        report(72, "未登录微信读书：使用本地阅读进度");
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        active_state = std::move(state);
    }
    return Error::kNone;
}

Error PrepareReaderArticle(BookInfo& info, PrepareProgressFn progress, void* user) {
    if (info.source != BookSource::kWeReadArticle || info.source_parent_id.empty() || info.source_id.empty()) {
        ESP_LOGW(kTag, "article prepare rejected: incomplete source metadata");
        return Error::kInvalidBook;
    }
    WeReadStore store;
    const std::string path = store.ArticleEpubPath(info.source_parent_id, info.source_id);
    if (path.empty()) {
        ESP_LOGW(kTag, "article prepare rejected: invalid cache path account=%s review=%s",
                 info.source_parent_id.c_str(), info.source_id.c_str());
        return Error::kInvalidBook;
    }
    auto valid_cached = [&]() {
        SdAccessTransaction access;
        if (!access) return false;
        struct stat st{};
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
        EpubDocument epub;
        return epub.Open(path.c_str(), false) && epub.SpineCount() > 0;
    };
    const bool cache_valid = valid_cached();
    ESP_LOGI(kTag, "article prepare cache_check account=%s review=%s valid=%d",
             info.source_parent_id.c_str(), info.source_id.c_str(), cache_valid ? 1 : 0);
    if (!cache_valid) {
        if (progress) progress(5, "正在准备公众号文章", user);
        WeReadService service;
        RemoteArticle article;
        article.review_id = info.source_id;
        article.title = info.title;
        const Error error = service.DownloadArticle(info.source_parent_id, article, progress, user);
        if (error != Error::kNone) {
            ESP_LOGW(kTag, "article prepare download failed account=%s review=%s error=%d",
                     info.source_parent_id.c_str(), info.source_id.c_str(), static_cast<int>(error));
            return error;
        }
        if (!valid_cached()) {
            ESP_LOGE(kTag, "article prepare downloaded cache failed validation account=%s review=%s",
                     info.source_parent_id.c_str(), info.source_id.c_str());
            return Error::kProtocol;
        }
    }
    info.path = path;
    info.format = BookFormat::kEpub;
    ESP_LOGI(kTag, "article prepare ready account=%s review=%s", info.source_parent_id.c_str(), info.source_id.c_str());
    if (progress) progress(100, "文章已准备好", user);
    return Error::kNone;
}

bool ApplyRemoteProgress(BookSession& session) {
    auto state = ActiveState(session.Info());
    if (!state) return false;
    if (state->remote_apply_done) return false;
    // 远端阅读时长按本次打开后的增量提交；即使远端位置较旧或离线，也要建立本次会话基线。
    state->reading_seconds_start = session.ReadingSeconds();
    if (!state->remote_progress_loaded) {
        state->remote_apply_done = true;
        ESP_LOGI(kTag, "progress comparison: remote position unavailable; keeping local book=%s",
                 state->book.book_id.c_str());
        return false;
    }
    if (!RemoteIsNewer(state->remote_progress, session)) {
        state->remote_apply_done = true;
        ESP_LOGI(kTag, "progress comparison: keeping local book=%s remote_pct=%.1f remote_chapter=%s remote_offset=%u remote_time=%llu local_time=%llu",
                 state->book.book_id.c_str(), state->remote_progress.fraction * 100.0f,
                 state->remote_progress.chapter_uid.c_str(),
                 static_cast<unsigned>(state->remote_progress.chapter_offset),
                 static_cast<unsigned long long>(state->remote_progress.update_time),
                 static_cast<unsigned long long>(BookSession::SavedReadingPositionTime(session.Info().path.c_str())));
        return false;
    }
    if (session.StructurePending()) {
        state->remote_apply_pending = true;
        ESP_LOGI(kTag, "remote progress deferred until structure ready book=%s chapter=%s offset=%u pct=%.1f",
                 state->book.book_id.c_str(), state->remote_progress.chapter_uid.c_str(),
                 static_cast<unsigned>(state->remote_progress.chapter_offset),
                 state->remote_progress.fraction * 100.0f);
        return false;
    }
    const auto& remote = state->remote_progress;
    int remote_index = -1;
    if (state->context && !remote.chapter_uid.empty()) {
        const auto it = std::find(state->context->chapter_uids.begin(), state->context->chapter_uids.end(),
                                  remote.chapter_uid);
        if (it != state->context->chapter_uids.end()) remote_index = static_cast<int>(it - state->context->chapter_uids.begin());
    }
    // 远端 chapterUid + chapterOffset 归一化成基于本地目录的书内 fraction。
    float remote_fraction = remote.fraction;
    if (state->context && remote_index >= 0 &&
        static_cast<size_t>(remote_index) < state->context->chapter_word_counts.size()) {
        uint64_t total_words = 0, words_before = 0;
        for (size_t i = 0; i < state->context->chapter_word_counts.size(); ++i) {
            const uint32_t words = state->context->chapter_word_counts[i];
            if (static_cast<int>(i) < remote_index) words_before += words;
            total_words += words;
        }
        if (total_words > 0) {
            const uint32_t words = state->context->chapter_word_counts[remote_index];
            const uint64_t within = std::min<uint64_t>(remote.chapter_offset, words);
            remote_fraction = static_cast<float>(words_before + within) / static_cast<float>(total_words);
        }
    }
    bool restored = false;
    int restored_chapter = -1;
    if (state->context && remote_index >= 0) {
        int local_chapter = -1;
        // 优先用章节标题把远端目录项映射到本地 EPUB 的目录项，不能假设下标相等。
        if (static_cast<size_t>(remote_index) < state->context->chapter_titles.size()) {
            const std::string& remote_title = state->context->chapter_titles[remote_index];
            if (!remote_title.empty()) {
                for (int toc = 0; toc < session.TocCount(); ++toc) {
                    const auto* entry = session.TocAt(toc);
                    if (entry && entry->title == remote_title && session.GoToToc(toc)) {
                        local_chapter = session.ChapterIndex();
                        break;
                    }
                }
            }
        }
        // 完整书且本地章节数与远端目录一致时，才允许按同一下标回退。
        if (local_chapter < 0 && session.ChapterCount() == static_cast<int>(state->context->chapter_uids.size())) {
            local_chapter = remote_index;
        }
        if (local_chapter >= 0 && static_cast<size_t>(remote_index) < state->context->chapter_word_counts.size()) {
            const uint32_t words = state->context->chapter_word_counts[remote_index];
            if (words > 0) {
                const int pct = static_cast<int>(std::min<uint64_t>(1000,
                    static_cast<uint64_t>(remote.chapter_offset) * 1000 / words));
                restored = session.GoToChapterProgress(local_chapter, pct);
                if (restored) restored_chapter = local_chapter;
            }
        }
    }
    if (!restored) {
        ESP_LOGW(kTag, "remote chapter position unavailable; falling back to normalized book percentage book=%s uid=%s pct=%.1f",
                 state->book.book_id.c_str(), remote.chapter_uid.c_str(), remote_fraction * 100.0f);
        restored = session.GoToReadingProgress(static_cast<int>(remote_fraction * 1000.0f));
    } else {
        ESP_LOGI(kTag, "remote chapter position restored book=%s uid=%s remote_index=%d local_chapter=%d offset=%u",
                 state->book.book_id.c_str(), remote.chapter_uid.c_str(), remote_index, restored_chapter,
                 static_cast<unsigned>(remote.chapter_offset));
    }
    state->remote_apply_pending = false;
    state->remote_apply_done = true;
    ESP_LOGI(kTag, "remote progress applied book=%s chapter=%s offset=%u raw_fraction=%.4f normalized_fraction=%.4f result=%d",
             state->book.book_id.c_str(), remote.chapter_uid.c_str(),
             static_cast<unsigned>(remote.chapter_offset), remote.fraction, remote_fraction, restored ? 1 : 0);
    return restored;
}

/** @brief 结构扫描完成后重试打开时被推迟的远端进度定位。 */
bool ApplyPendingRemoteProgress(BookSession& session) {
    auto state = ActiveState(session.Info());
    if (!state || !state->remote_apply_pending || session.StructurePending()) return false;
    return ApplyRemoteProgress(session);
}

void OnProgressSaved(const BookSession& session, void*) {
    auto state = ActiveState(session.Info());
    if (!state || !state->context || state->context->chapter_uids.empty()) {
        ESP_LOGW(kTag, "progress snapshot skipped book=%s reason=context_unavailable", session.Info().source_id.c_str());
        return;
    }
    // 远端位置还没应用前不要上传本地进度，否则会用打开时的旧本地位置覆盖云端新进度。
    if (state->remote_progress_loaded && !state->remote_apply_done) return;
    ProgressReport report;
    report.state = state;
    report.chapter_index = std::clamp(session.ChapterIndex(), 0,
                                      static_cast<int>(state->context->chapter_uids.size()) - 1);
    report.page_index = std::max(0, session.CurrentPage());
    report.page_count = std::max(1, session.PageCount());
    if (static_cast<size_t>(report.chapter_index) < state->context->chapter_word_counts.size()) {
        const auto words = state->context->chapter_word_counts[report.chapter_index];
        report.chapter_offset = static_cast<uint32_t>(static_cast<uint64_t>(words) * report.page_index /
                                                      report.page_count);
    }
    report.percent = std::clamp(session.ReadingProgressX10() / 10, 0, 100);
    const auto total_seconds = session.ReadingSeconds();
    report.reading_seconds_total = total_seconds >= state->reading_seconds_start
                                       ? total_seconds - state->reading_seconds_start : 0;
    if (const auto* page = session.CurrentPageData()) {
        size_t count = 0;
        for (const auto& item : page->items) {
            if (item.kind != ContentKind::kText) continue;
            for (size_t pos = 0; pos < item.text.size() && count < 20;) {
                const unsigned char lead = static_cast<unsigned char>(item.text[pos]);
                const size_t width = lead < 0x80 ? 1 : (lead & 0xe0) == 0xc0 ? 2 :
                                     (lead & 0xf0) == 0xe0 ? 3 : (lead & 0xf8) == 0xf0 ? 4 : 1;
                if (pos + width > item.text.size()) break;
                report.summary.append(item.text, pos, width);
                pos += width;
                ++count;
            }
            if (count >= 20) break;
        }
    }
    QueueReport(std::move(report));
}

void EndReaderSession(const BookSession* session) {
    if (!session || session->Info().source != BookSource::kWeRead) return;
    std::lock_guard<std::mutex> lock(state_mutex);
    if (active_state && active_state->book.book_id == session->Info().source_id) active_state.reset();
}

}  // namespace reader::weread
