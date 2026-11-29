#pragma once
#include <lvgl.h>

/** 创建在线书架；先显示缓存，用户可点击刷新同步远端书架。 */
lv_obj_t* CreateWeReadShelfScreen();
/** 登录成功后创建书架；先显示缓存，再自动同步一次远端书架。 */
lv_obj_t* CreateWeReadShelfScreenAfterLogin();
/** 创建只读本地书架缓存的离线页面。 */
lv_obj_t* CreateWeReadOfflineShelfScreen();
