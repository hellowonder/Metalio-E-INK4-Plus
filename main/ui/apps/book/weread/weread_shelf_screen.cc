#include "ui/apps/book/weread/weread_shelf_screen.h"

#include "ui/apps/book/shelf/book_bookshelf.h"
#include "ui/apps/book/weread/weread_login_screen.h"
#include "ui/apps/book/weread/weread_shelf_model.h"
#include "business/weread/weread_service.h"
#include "business/weread/weread_service.h"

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
    const bool has_local_session = !offline_only && reader::weread::WeReadService{}.IsLoggedIn();
    auto model = std::make_shared<reader::weread::ui::WeReadShelfModel>(sync_on_open, offline_only,
                                                                        !has_local_session && !offline_only);
    const char* title = offline_only ? "微信读书（离线）"
                                     : has_local_session ? "微信读书（已登录）" : "微信读书（未登录）";
    return CreateBookshelfScreen(std::move(model), title, true,
                                 offline_only ? CreateOfflineLoginScreen : CreateRefreshLoginScreen,
                                 CreateRefreshLoginScreen);
}
}  // namespace

lv_obj_t* CreateWeReadShelfScreen() { return CreateShelf(false, false); }
lv_obj_t* CreateWeReadShelfScreenAfterLogin() { return CreateShelf(true, false); }
lv_obj_t* CreateWeReadOfflineShelfScreen() { return CreateShelf(false, true); }
