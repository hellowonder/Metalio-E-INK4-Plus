#include "ui/apps/book/shelf/local_shelf_model.h"

#include "business/reader/book_library.h"
#include "business/reader/book_cover_sidecar.h"
#include "business/reader/list_thumbnail_cache.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"

#include <cstring>
#include <sys/stat.h>
#include <utility>

namespace reader::book_screen {
namespace {

class LocalBookModel final : public IBookModel {
public:
    explicit LocalBookModel(BookInfo info) : info_(std::move(info)) {
        metadata_.title = info_.title;
        metadata_.author = info_.author;
        metadata_.local_path = info_.path;
        metadata_.format = info_.format;
        metadata_.file_size = info_.file_size;
        metadata_.modified_at = info_.mtime;
    }
    const BookMetadata& Metadata() const override { return metadata_; }
    bool LoadCachedCover(int width, int height, ::RasterImage& out) const override {
        if (info_.file_size == 0 && info_.mtime == 0) return false;  // Home snapshot lacks file-version metadata.
        return GetListThumbnail(info_.path.c_str(), width, height, info_.file_size, info_.mtime, out) && !out.empty();
    }
    ModelResult LoadCover(int width, int height, ::RasterImage& out,
                          const std::atomic<bool>* cancelled) override {
        if (cancelled && cancelled->load(std::memory_order_acquire))
            return {ModelResultCode::kCancelled, "cover request cancelled"};
        if (LoadCachedCover(width, height, out)) return {};
        SdAccessTransaction access;
        if (!access || SdAccessIsQuiescing())
            return {ModelResultCode::kUnavailable, "SD card is unavailable"};
        if (info_.file_size == 0 && info_.mtime == 0) {
            struct stat file_status {};
            if (stat(info_.path.c_str(), &file_status) != 0 || !S_ISREG(file_status.st_mode))
                return {ModelResultCode::kUnavailable, "local book is unavailable"};
            info_.file_size = static_cast<size_t>(file_status.st_size);
            info_.mtime = file_status.st_mtime;
            metadata_.file_size = info_.file_size;
            metadata_.modified_at = info_.mtime;
        }
        if (LoadCachedCover(width, height, out)) return {};
        if (BookCoverLoader_LoadBookDetailCover(info_, width, height, out) && !out.empty()) {
            CacheListThumbnail(info_.path.c_str(), width, height, info_.file_size, info_.mtime, out);
            return {};
        }
        return {ModelResultCode::kUnavailable, "local thumbnail is not cached"};
    }
private:
    BookInfo info_;
    BookMetadata metadata_;
};

}  // namespace

std::shared_ptr<IBookModel> CreateLocalBookModel(BookInfo info) {
    return std::make_shared<LocalBookModel>(std::move(info));
}

bool LocalShelfModel::Accept(const char* path, bool directory) {
    // HACK: WeRead EPUB 目前必须留在 books 下，以便复用阅读器的进度、最近阅读等路径逻辑；
    // 但 WeRead 有独立书架，因此不要把它的存储目录作为普通本地文件夹展示。
    if (directory && path && std::strcmp(path, SD_PATH_WEREAD_BOOKS) == 0) return false;
    return directory || DetectFormatByPath(path) != BookFormat::kUnknown;
}

void LocalShelfModel::RequestPage(const std::string& container_id, int page, int page_size,
                                  const std::string& query) {
    requested_container_ = container_id.empty() ? kDefaultBooksDir : container_id;
    const bool searching = !query.empty();
    const std::string root = searching ? kDefaultBooksDir : requested_container_;
    const uint32_t revision = BookLibraryRevision();
    const bool refresh = library_revision_ != 0 && library_revision_ != revision;
    library_revision_ = revision;
    directory_.Request({root}, Accept, page, page_size, refresh, nullptr, true,
                       query, searching);
}

bool LocalShelfModel::PollPage(ShelfPage& page) {
    SdDirectoryPage::Result result;
    if (!directory_.Poll(result)) return false;
    page = {};
    page.container_id = requested_container_;
    page.page = result.page;
    page.ok = result.ok;
    page.page_count_known = directory_.Counted();
    page.page_count = directory_.Pages();
    if (!result.ok) {
        page.result = {ModelResultCode::kFailed, "failed to read SD card directory"};
        return true;
    }
    page.result = {};
    page.entries.reserve(result.entries.size());
    for (const auto& item : result.entries) {
        ShelfEntry entry;
        entry.id = item.path;
        entry.title = item.path.substr(item.path.find_last_of('/') + 1);
        if (item.directory) {
            entry.kind = ShelfEntry::Kind::kFolder;
            entry.container_id = item.path;
        } else {
            BookInfo info;
            info.path = item.path;
            info.title = item.title.empty() ? TitleFromPath(entry.title.c_str()) : item.title;
            info.format = DetectFormatByPath(entry.title.c_str());
            info.file_size = item.bytes;
            info.mtime = item.mtime;
            entry.title = info.title;
            entry.book = std::make_shared<LocalBookModel>(std::move(info));
        }
        page.entries.push_back(std::move(entry));
    }
    return true;
}

}  // namespace reader::book_screen
