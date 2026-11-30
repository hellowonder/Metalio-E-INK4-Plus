#pragma once

#include <lvgl.h>

/** Create the article list for a subscribed WeRead public account. */
lv_obj_t* CreateWeReadArticlesScreen(const char* account_id, const char* account_title);
/** Resume the article list after the shared reader returns. */
lv_obj_t* CreateWeReadArticlesScreenFromState();
lv_obj_t* CreateWeReadArticlesScreenAfterLogin();
