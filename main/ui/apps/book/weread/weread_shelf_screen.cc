#include "ui/apps/book/weread/weread_shelf_screen.h"

#include "ui/apps/book/shelf/book_bookshelf.h"
#include "ui/apps/book/weread/weread_login_screen.h"
#include "ui/apps/book/weread/weread_shelf_model.h"

#include <memory>

namespace {
lv_obj_t* CreateRefreshLoginScreen() {
    return CreateWeReadLoginScreen(CreateWeReadShelfScreenAfterLogin, CreateWeReadShelfScreen,
                                   CreateWeReadOfflineShelfScreen);
}

lv_obj_t* CreateOfflineLoginScreen() {
    return CreateWeReadLoginScreen(CreateWeReadShelfScreenAfterLogin, CreateWeReadOfflineShelfScreen,
                                   CreateWeReadOfflineShelfScreen);
}

lv_obj_t* CreateShelf(bool sync_on_open, bool offline_only) {
    auto model = std::make_shared<reader::weread::ui::WeReadShelfModel>(sync_on_open, offline_only);
    return CreateBookshelfScreen(std::move(model), offline_only ? "微信读书（离线）" : "微信读书", true,
                                 offline_only ? CreateOfflineLoginScreen : nullptr,
                                 CreateRefreshLoginScreen);
}
}  // namespace

lv_obj_t* CreateWeReadShelfScreen() { return CreateShelf(false, false); }
lv_obj_t* CreateWeReadShelfScreenAfterLogin() { return CreateShelf(true, false); }
lv_obj_t* CreateWeReadOfflineShelfScreen() { return CreateShelf(false, true); }
