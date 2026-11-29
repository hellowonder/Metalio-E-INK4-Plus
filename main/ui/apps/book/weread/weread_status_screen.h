#pragma once
#include <lvgl.h>

/** 登录状态中间页：后台检查本机会话，再进入登录页或微信读书书架。 */
lv_obj_t* CreateWeReadStatusScreen();
