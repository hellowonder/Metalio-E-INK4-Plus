#include "ui/apps/book/weread/weread_shelf_model.h"

#include "board.h"
#include "business/weread/weread_store.h"
#include "business/weread/weread_service.h"
#include "business/weread/weread_error_text.h"
#include "business/reader/book_cover_sidecar.h"
#include "business/reader/list_thumbnail_cache.h"
#include "boards/common/storage/sd_access.h"
#include "infra/image/image_decode.h"
#include "infra/network/http/http_download_file.h"
#include "infra/tasks/task_create.h"
#include "power_policy.h"

#include <algorithm>
#include <cstdio>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace reader::weread::ui {
namespace {
constexpr char kTag[] = "WeRead";

bool IsCancelled(void* raw) {
    const auto* flag = static_cast<const std::atomic<bool>*>(raw);
    return flag && flag->load(std::memory_order_acquire);
}

std::string NormalizeCoverUrl(std::string url) {
    if (url.starts_with("//")) return "https:" + url;
    if (url.starts_with('/')) return "https://res.weread.qq.com" + url;
    return url;
}

uint32_t CoverUrlRevision(const std::string& url) {
    uint32_t hash = 2166136261u;
    for (const unsigned char byte : url) {
        hash = (hash ^ byte) * 16777619u;
    }
    return hash;
}

std::string CoverCacheKey(const std::string& book_id) {
    return "weread:" + book_id;
}

/** 日志保留 scheme/host/path，去掉可能带签名的 query，避免泄露访问凭据。 */
std::string LoggableCoverUrl(const std::string& url) {
    const size_t query = url.find('?');
    if (query == std::string::npos) return url;
    return url.substr(0, query) + "?<redacted>";
}

std::vector<reader::book_screen::ShelfEntry> MakeEntries(
    const std::vector<reader::weread::RemoteBook>& books) {
    std::vector<reader::book_screen::ShelfEntry> entries;
    entries.reserve(books.size());
    for (const auto& remote : books) {
        auto book = std::make_shared<WeReadBookModel>(remote);
        reader::book_screen::ShelfEntry entry;
        entry.kind = reader::book_screen::ShelfEntry::Kind::kBook;
        entry.id = remote.book_id;
        entry.title = remote.title;
        entry.book = std::move(book);
        entries.push_back(std::move(entry));
    }
    auto category = [](const auto& entry) {
        if (entry.id.starts_with("MP_WXS_")) return 2;
        const auto& metadata = entry.book->Metadata();
        return metadata.file_size > 0 ? 0 : 1;
    };
    std::stable_sort(entries.begin(), entries.end(), [&](const auto& left, const auto& right) {
        return category(left) < category(right);
    });
    return entries;
}
}  // namespace

WeReadBookModel::WeReadBookModel(reader::weread::RemoteBook book)
    : WeReadBookModel(book, reader::weread::WeReadStore{}.LocalEpubPath(book)) {
    if (metadata_.source_id.starts_with("MP_WXS_")) return;
    SdAccessTransaction access;
    struct stat file{};
    if (access && stat(metadata_.local_path.c_str(), &file) == 0 && S_ISREG(file.st_mode) && file.st_size > 0)
        metadata_.file_size = file.st_size;
}

WeReadBookModel::WeReadBookModel(reader::weread::RemoteBook book, std::string local_epub_path)
    : remote_(std::move(book)) {
    metadata_.id = remote_.book_id;
    metadata_.title = remote_.title;
    metadata_.author = remote_.author;
    metadata_.cover_url = remote_.cover_url;
    metadata_.format = BookFormat::kEpub;
    metadata_.source = BookSource::kWeRead;
    metadata_.source_id = remote_.book_id;
    metadata_.local_path = local_epub_path.empty() ? reader::weread::WeReadStore{}.LocalEpubPath(remote_)
                                                   : std::move(local_epub_path);
}

bool WeReadBookModel::LoadCachedCover(int max_width, int max_height, ::RasterImage& out) const {
    if (max_width <= 0 || max_height <= 0) return false;
    if (remote_.cover_url.empty())
        return GetLatestListThumbnail(CoverCacheKey(remote_.book_id).c_str(), max_width, max_height, out);
    return GetListThumbnail(CoverCacheKey(remote_.book_id).c_str(), max_width, max_height,
                            remote_.cover_url.size(), CoverUrlRevision(remote_.cover_url), out);
}

reader::book_screen::ModelResult WeReadBookModel::LoadCover(
    int max_width, int max_height, ::RasterImage& out, const std::atomic<bool>* cancelled) {
    using Code = reader::book_screen::ModelResultCode;
    out.Reset();
    if (max_width <= 0 || max_height <= 0)
        return {Code::kFailed, "cover target size is invalid"};
    if (cancelled && cancelled->load(std::memory_order_acquire))
        return {Code::kCancelled, "cover request cancelled"};

    reader::weread::WeReadStore store;
    reader::weread::RemoteBook book = remote_;
    const std::string list_cache_key = CoverCacheKey(book.book_id);
    if (book.cover_url.empty()) {
        std::vector<reader::weread::RemoteBook> cached_shelf;
        if (store.LoadShelf(cached_shelf)) {
            const auto found = std::find_if(cached_shelf.begin(), cached_shelf.end(), [&](const auto& item) {
                return item.book_id == book.book_id;
            });
            if (found != cached_shelf.end()) book = *found;
        }
    }
    if (book.cover_url.empty() && GetLatestListThumbnail(list_cache_key.c_str(), max_width, max_height, out))
        return {};

    auto load_embedded = [&]() {
        if (metadata_.local_path.empty()) return false;
        SdAccessTransaction access;
        if (!access || SdAccessIsQuiescing()) return false;
        BookInfo info;
        info.path = metadata_.local_path;
        info.title = metadata_.title;
        info.author = metadata_.author;
        info.format = metadata_.format;
        info.source = BookSource::kWeRead;
        info.source_id = metadata_.source_id;
        return BookCoverLoader_LoadBookDetailCover(info, max_width, max_height, out, cancelled);
    };

    if (book.cover_url.empty()) {
        if (!metadata_.local_path.empty() && load_embedded() && !out.empty()) {
            CacheListThumbnail(CoverCacheKey(book.book_id).c_str(), max_width, max_height, 0, 0, out);
            return {};
        }
        return {Code::kUnavailable, "WeRead cover metadata is unavailable"};
    }

    const size_t list_cache_bytes = book.cover_url.size();
    const int64_t list_cache_revision = CoverUrlRevision(book.cover_url);
    if (GetListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision, out))
        return {};

    const std::string cache_path = store.CachedCoverPath(book);
    if (!cache_path.empty()) {
        bool exists = false;
        {
            SdAccessTransaction access;
            struct stat st {};
            exists = access && stat(cache_path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
            if (exists && DecodeImageFileToL8(cache_path.c_str(), max_width, max_height, out,
                                               cancelled ? IsCancelled : nullptr,
                                               const_cast<std::atomic<bool>*>(cancelled))) {
                out.BindDsc();
                CacheListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision,
                                   out);
                return {};
            }
        }
        if (cancelled && cancelled->load(std::memory_order_acquire))
            return {Code::kCancelled, "cover request cancelled"};
        if (exists) {
            ESP_LOGW(kTag, "invalid cached cover; removing book=%s", book.book_id.c_str());
            SdAccessTransaction access;
            if (access) unlink(cache_path.c_str());
            out.Reset();
        }
    }
    if (cancelled && cancelled->load(std::memory_order_acquire))
        return {Code::kCancelled, "cover request cancelled"};

    const std::string missing_path = cache_path.empty() ? std::string{} : cache_path + ".missing.img";
    bool missing = false;
    if (!missing_path.empty()) {
        SdAccessTransaction access;
        struct stat st {};
        missing = access && stat(missing_path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    }
    if (missing) {
        if (load_embedded() && !out.empty()) {
            CacheListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision, out);
            return {};
        }
        return {Code::kUnavailable, "WeRead cover URL is unavailable"};
    }

    PowerNeedHold network_hold(PowerNeed::OtaDownload);
    if (!Board::GetInstance().EnsureNetworkReady()) {
        if (load_embedded() && !out.empty()) {
            CacheListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision,
                               out);
            return {};
        }
        return {Code::kUnavailable, "network unavailable"};
    }
    std::string error;
    const std::string url = NormalizeCoverUrl(book.cover_url);
    int status = 0;
    auto downloaded = DownloadHttpToCache(url.c_str(), error, nullptr,
                                          cancelled ? IsCancelled : nullptr,
                                          const_cast<std::atomic<bool>*>(cancelled),
                                          HttpCacheApp::Books, &status);
    // 微信读书封面常返回 302，通用下载器不跟随重定向；这里用 WeRead 图片下载通道。
    if (!downloaded && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
        !cache_path.empty() && store.EnsureStore()) {
        const std::string redirect_path = cache_path + ".redirect.img";
        remove(redirect_path.c_str());
        WeReadService service;
        if (service.IsLoggedIn() && service.DownloadCover(url, redirect_path.c_str()) &&
            DecodeImageFileToL8(redirect_path.c_str(), max_width, max_height, out,
                                cancelled ? IsCancelled : nullptr,
                                const_cast<std::atomic<bool>*>(cancelled))) {
            out.BindDsc();
            store.SaveCoverCache(book, redirect_path);
            CacheListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision, out);
            remove(redirect_path.c_str());
            return {};
        }
        remove(redirect_path.c_str());
        ESP_LOGW(kTag, "cover redirect download failed book=%s url=%s error=%d", book.book_id.c_str(),
                 LoggableCoverUrl(url).c_str(), static_cast<int>(service.LastError()));
    }
    if (!downloaded) {
        ESP_LOGW(kTag, "cover download failed book=%s url=%s status=%d error=%s",
                 book.book_id.c_str(), LoggableCoverUrl(url).c_str(), status,
                 error.empty() ? "unknown" : error.c_str());
        if ((status == 404 || status == 410) && !missing_path.empty() && store.EnsureStore()) {
            SdAccessTransaction access;
            if (access) {
                if (FILE* marker = std::fopen(missing_path.c_str(), "wb")) std::fclose(marker);
            }
        }
        if (load_embedded() && !out.empty()) {
            CacheListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision,
                               out);
            return {};
        }
        std::string message = error.empty() ? "cover download failed" : std::move(error);
        message += " url=" + LoggableCoverUrl(url) + " status=" + std::to_string(status);
        return {cancelled && cancelled->load(std::memory_order_acquire) ? Code::kCancelled : Code::kUnavailable,
                std::move(message)};
    }
    if (cancelled && cancelled->load(std::memory_order_acquire))
        return {Code::kCancelled, "cover request cancelled"};
    if (!DecodeImageFileToL8(downloaded->path.c_str(), max_width, max_height, out,
                             cancelled ? IsCancelled : nullptr,
                             const_cast<std::atomic<bool>*>(cancelled))) {
        out.Reset();
        return {cancelled && cancelled->load(std::memory_order_acquire) ? Code::kCancelled : Code::kFailed,
                "cover image could not be decoded"};
    }
    out.BindDsc();
    store.SaveCoverCache(book, downloaded->path);
    CacheListThumbnail(list_cache_key.c_str(), max_width, max_height, list_cache_bytes, list_cache_revision, out);
    return {};
}

reader::book_screen::ShelfCapabilities WeReadShelfModel::Capabilities() const {
    reader::book_screen::ShelfCapabilities c;
    c.requires_sd = true;
    c.refresh = !offline_only_ && !login_required_;
    c.login = offline_only_ || login_required_;
    return c;
}

struct WeReadShelfModel::WorkerArgs {
    std::shared_ptr<WeReadShelfModel> model;
    bool refresh = false;
    uint32_t generation = 0;
};

void WeReadShelfModel::Start(bool refresh, uint32_t generation) {
    std::shared_ptr<WeReadShelfModel> self;
    try {
        self = shared_from_this();
    } catch (const std::bad_weak_ptr&) {
        Publish({reader::book_screen::ModelResultCode::kFailed,
                 "WeRead shelf model must be owned by shared_ptr"}, refresh, generation);
        return;
    }
    auto args = std::unique_ptr<WorkerArgs>(new (std::nothrow) WorkerArgs{std::move(self), refresh, generation});
    if (!args || FirmwareCreateTask(Worker, refresh ? "weread_refresh" : "weread_shelf",
                                    14 * 1024, args.get(), tskIDLE_PRIORITY + 2, nullptr,
                                    tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        Publish({reader::book_screen::ModelResultCode::kFailed, "无法启动微信读书书架任务"}, refresh, generation);
        return;
    }
    args.release();
}

void WeReadShelfModel::Worker(void* raw) {
    std::unique_ptr<WorkerArgs> args(static_cast<WorkerArgs*>(raw));
    if (args && args->model) args->model->Run(args->refresh, args->generation);
    vTaskDeleteWithCaps(nullptr);
}

bool WeReadShelfModel::IsCurrent(uint32_t generation) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !cancelled_ && generation_ == generation;
}

bool WeReadShelfModel::SetEntries(uint32_t generation,
                                  const std::vector<reader::weread::RemoteBook>& books) {
    auto entries = MakeEntries(books);
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_ || generation_ != generation) return false;
    entries_ = std::move(entries);
    page_count_known_ = true;
    return true;
}

void WeReadShelfModel::Run(bool refresh, uint32_t generation) {
    using Code = reader::book_screen::ModelResultCode;
    reader::weread::WeReadStore store;
    std::vector<reader::weread::RemoteBook> cached_books;
    bool cache_exists = false;
    const bool cache_ok = store.LoadShelf(cached_books, &cache_exists);
    if (!cache_ok) {
        Publish({Code::kUnavailable, "读取微信读书本地书架缓存失败"}, refresh, generation);
        return;
    }
    if (!IsCurrent(generation)) return;

    bool force_sync = refresh;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool sync_after_login = std::exchange(sync_on_open_, false);
        force_sync = refresh || sync_after_login;
        if (cancelled_ || generation_ != generation) return;
    }
    if (offline_only_) {
        if (cache_exists) {
            if (!SetEntries(generation, cached_books)) return;
        } else {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cancelled_ || generation_ != generation) return;
            entries_.clear();
            page_count_known_ = true;
        }
        Publish({Code::kOk, cache_exists ? "离线书架缓存" : "没有本地书架缓存"}, refresh, generation);
        return;
    }
    if (!force_sync && cache_exists) {
        if (!SetEntries(generation, cached_books)) return;
        Publish({Code::kOk, "显示本地缓存"}, refresh, generation);
        return;
    }
    const bool logged_in = service_.IsLoggedIn();
    const bool network_ready = Board::GetInstance().IsNetworkReady();
    if (!logged_in && force_sync) {
        if (cache_exists) {
            if (!SetEntries(generation, cached_books)) return;
        }
        Publish({Code::kAuthenticationRequired, "尚未登录微信读书"}, refresh, generation);
        return;
    }
    if (!network_ready || !logged_in) {
        if (cache_exists) {
            if (!SetEntries(generation, cached_books)) return;
            Publish({Code::kOk, "离线显示本地缓存"}, refresh, generation);
        } else {
            Publish({Code::kAuthenticationRequired, "需要登录微信读书"}, refresh, generation);
        }
        return;
    }

    std::vector<reader::weread::RemoteBook> remote_books;
    reader::weread::Error error = reader::weread::Error::kNone;
    if (service_.SyncShelf(remote_books, error)) {
        if (!SetEntries(generation, remote_books)) return;
        Publish({Code::kOk, refresh ? "书架已更新" : "书架已同步"}, refresh, generation);
        return;
    }
    if (error == reader::weread::Error::kSessionExpired || error == reader::weread::Error::kLoginRequired) {
        if (cache_exists) {
            if (!SetEntries(generation, cached_books)) return;
        }
        Publish({Code::kAuthenticationRequired, reader::weread::ErrorText(error)}, refresh, generation);
        return;
    }
    if (cache_exists) {
        if (!SetEntries(generation, cached_books)) return;
        Publish({Code::kOk, "同步失败，继续显示本地缓存"}, refresh, generation);
        return;
    }
    Publish({Code::kUnavailable, reader::weread::ErrorText(error)}, refresh, generation);
}

void WeReadShelfModel::Publish(reader::book_screen::ModelResult result, bool refresh, uint32_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_ || generation_ != generation) {
        return;
    }
    worker_alive_ = false;
    ready_page_ = {};
    ready_page_.page = requested_page_;
    ready_page_.refresh_result = refresh;
    ready_page_.page_count_known = page_count_known_;
    ready_page_.page_count = std::max(1, static_cast<int>(
        (entries_.size() + requested_page_size_ - 1) / requested_page_size_));
    ready_page_.result = std::move(result);
    ready_page_.ok = static_cast<bool>(ready_page_.result) ||
                     (ready_page_.result.code == reader::book_screen::ModelResultCode::kOk);
    if (ready_page_.result.code == reader::book_screen::ModelResultCode::kAuthenticationRequired)
        ready_page_.ok = false;
    const size_t first = static_cast<size_t>(requested_page_) * requested_page_size_;
    const size_t last = std::min(entries_.size(), first + static_cast<size_t>(requested_page_size_));
    if (first < last)
        ready_page_.entries.insert(ready_page_.entries.end(), entries_.begin() + first, entries_.begin() + last);
    page_ready_ = true;
    worker_alive_ = false;
}

void WeReadShelfModel::RequestPage(const std::string& container_id, int page, int page_size,
                                  const std::string& /*query*/) {
    bool start = false;
    uint32_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = false;
        requested_page_ = std::max(0, page);
        requested_page_size_ = std::max(1, page_size);
        page_ready_ = false;
        if (!container_id.empty()) {
            ++generation_;
            worker_alive_ = false;
            ready_page_ = {};
            ready_page_.page = requested_page_;
            ready_page_.result = {reader::book_screen::ModelResultCode::kUnsupported,
                                  "微信读书书架不支持文件夹"};
            page_ready_ = true;
            return;
        }
        if (!worker_alive_) {
            worker_alive_ = true;
            start = true;
            ++generation_;
        }
        generation = generation_;
    }
    if (start) Start(false, generation);
}

void WeReadShelfModel::RequestRefresh() {
    uint32_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = false;
        page_ready_ = false;
        ++generation_;
        worker_alive_ = true;
        generation = generation_;
    }
    Start(true, generation);
}

bool WeReadShelfModel::PollPage(reader::book_screen::ShelfPage& page) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!page_ready_) return false;
    page = std::move(ready_page_);
    ready_page_ = {};
    page_ready_ = false;
    return true;
}

void WeReadShelfModel::Cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    page_ready_ = false;
    worker_alive_ = false;
    ++generation_;
}

int WeReadShelfModel::PageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::max(1, static_cast<int>((entries_.size() + requested_page_size_ - 1) / requested_page_size_));
}

bool WeReadShelfModel::HasKnownPageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return page_count_known_;
}

}  // namespace reader::weread::ui

namespace reader::book_screen {
std::shared_ptr<IBookModel> CreateRecentWeReadBookModel(const BookInfo& info) {
    reader::weread::RemoteBook book;
    book.book_id = info.source_id;
    book.title = info.title;
    book.author = info.author;
    return std::make_shared<reader::weread::ui::WeReadBookModel>(std::move(book), info.path);
}
}  // namespace reader::book_screen
