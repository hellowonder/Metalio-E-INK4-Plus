#pragma once

#include "business/reader/reader_types.h"
#include "infra/image/raster_image.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace reader::book_screen {

struct BookMetadata {
    std::string id;
    std::string title;
    std::string author;
    std::string cover_url;
    std::string local_path;
    ::BookFormat format = ::BookFormat::kUnknown;
    size_t file_size = 0;
    int64_t modified_at = 0;
    ::BookSource source = ::BookSource::kLocal;
    std::string source_id;
};

struct ShelfCapabilities {
    bool folders = false;
    bool delete_books = false;
    bool multi_select = false;
    bool list_view = false;
    bool requires_sd = false;
    bool refresh = false;
    bool search = false;
    bool login = false;
};

enum class ModelResultCode : uint8_t {
    kOk, kAuthenticationRequired, kUnavailable, kFailed, kUnsupported, kCancelled
};

struct ModelResult {
    ModelResultCode code = ModelResultCode::kOk;
    std::string message;
    explicit operator bool() const { return code == ModelResultCode::kOk; }
};

class IBookModel {
public:
    virtual ~IBookModel() = default;
    virtual const BookMetadata& Metadata() const = 0;
    /** Fast RAM-cache lookup for a rendered cover; implementations choose the correct source key. */
    virtual bool LoadCachedCover(int, int, ::RasterImage&) const { return false; }
    virtual ModelResult LoadCover(int max_width, int max_height, ::RasterImage& out,
                                  const std::atomic<bool>* cancelled = nullptr) = 0;
};

struct ShelfEntry {
    enum class Kind : uint8_t { kBook, kFolder };
    Kind kind = Kind::kBook;
    std::string id;
    std::string title;
    std::string container_id;
    std::shared_ptr<IBookModel> book;
};

struct ShelfPage {
    std::string container_id;
    int page = 0;
    bool ok = false;
    bool page_count_known = false;
    bool refresh_result = false;
    int page_count = 1;
    ModelResult result{ModelResultCode::kFailed, {}};
    std::vector<ShelfEntry> entries;
};

/** A source-neutral asynchronous book-shelf model. UI polls completed page results. */
class IShelfModel {
public:
    virtual ~IShelfModel() = default;
    virtual ShelfCapabilities Capabilities() const = 0;
    virtual void RequestPage(const std::string& container_id, int page, int page_size,
                             const std::string& query = {}) = 0;
    virtual bool PollPage(ShelfPage& page) = 0;
    virtual void RequestRefresh() {}
    virtual void Cancel() = 0;
    virtual int PageCount() const = 0;
    virtual bool HasKnownPageCount() const = 0;
};

}  // namespace reader::book_screen
