#pragma once

#include "business/weread/weread_service.h"
#include "ui/apps/book/shelf/book_shelf_model.h"

#include <memory>
#include <mutex>

namespace reader::weread::ui {

class WeReadBookModel final : public reader::book_screen::IBookModel {
public:
    explicit WeReadBookModel(reader::weread::RemoteBook book);
    WeReadBookModel(reader::weread::RemoteBook book, std::string local_epub_path);
    const reader::book_screen::BookMetadata& Metadata() const override { return metadata_; }
    bool LoadCachedCover(int max_width, int max_height, ::RasterImage& out) const override;
    reader::book_screen::ModelResult LoadCover(int max_width, int max_height,
                                                ::RasterImage& out,
                                                const std::atomic<bool>* cancelled = nullptr) override;
private:
    reader::weread::RemoteBook remote_;
    reader::book_screen::BookMetadata metadata_;
};

/** Cache-first asynchronous WeRead shelf source consumed by the common bookshelf screen. */
class WeReadShelfModel final : public reader::book_screen::IShelfModel,
                               public std::enable_shared_from_this<WeReadShelfModel> {
public:
    explicit WeReadShelfModel(bool sync_on_open = false, bool offline_only = false,
                              bool login_required = false)
        : sync_on_open_(sync_on_open), offline_only_(offline_only), login_required_(login_required) {}
    reader::book_screen::ShelfCapabilities Capabilities() const override;
    void RequestPage(const std::string& container_id, int page, int page_size,
                     const std::string& query = {}) override;
    bool PollPage(reader::book_screen::ShelfPage& page) override;
    void RequestRefresh() override;
    void Cancel() override;
    int PageCount() const override;
    bool HasKnownPageCount() const override;
private:
    struct WorkerArgs;
    static void Worker(void* context);
    void Start(bool refresh, uint32_t generation);
    void Run(bool refresh, uint32_t generation);
    bool IsCurrent(uint32_t generation) const;
    bool SetEntries(uint32_t generation, const std::vector<reader::weread::RemoteBook>& books);
    void Publish(reader::book_screen::ModelResult result, bool refresh, uint32_t generation);

    reader::weread::WeReadService service_;
    mutable std::mutex mutex_;
    std::vector<reader::book_screen::ShelfEntry> entries_;
    reader::book_screen::ShelfPage ready_page_;
    bool page_ready_ = false;
    bool worker_alive_ = false;
    bool cancelled_ = false;
    bool sync_on_open_ = false;
    bool offline_only_ = false;
    bool login_required_ = false;
    bool page_count_known_ = false;
    int requested_page_ = 0;
    int requested_page_size_ = 9;
    uint32_t generation_ = 0;
};

}  // namespace reader::weread::ui

namespace reader::book_screen {
std::shared_ptr<IBookModel> CreateRecentWeReadBookModel(const BookInfo& info);
}
