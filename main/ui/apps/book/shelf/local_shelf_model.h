#pragma once

#include "ui/apps/book/shelf/book_shelf_model.h"
#include "boards/common/storage/sd_directory_page.h"

namespace reader::book_screen {

/** Local filesystem implementation behind the shared book-shelf screen. */
class LocalShelfModel final : public IShelfModel {
public:
    ShelfCapabilities Capabilities() const override {
        ShelfCapabilities c;
        c.folders = c.delete_books = c.multi_select = c.list_view = c.requires_sd = c.search = true;
        return c;
    }
    void RequestPage(const std::string& container_id, int page, int page_size,
                     const std::string& query = {}) override;
    bool PollPage(ShelfPage& page) override;
    void Cancel() override { directory_.Cancel(); }
    int PageCount() const override { return directory_.Pages(); }
    bool HasKnownPageCount() const override { return directory_.Counted(); }

private:
    static bool Accept(const char* path, bool directory);
    SdDirectoryPage directory_;
    std::string requested_container_;
    uint32_t library_revision_ = 0;
};

/** Create the source model used by shared cover cells for a local book. */
std::shared_ptr<IBookModel> CreateLocalBookModel(BookInfo info);

}  // namespace reader::book_screen
