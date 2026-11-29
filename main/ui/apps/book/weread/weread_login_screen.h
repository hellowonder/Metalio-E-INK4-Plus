#pragma once

#include "lvgl.h"

/** 页面工厂：创建并返回一个新 LVGL 页面。 */
using WeReadScreenFactory = lv_obj_t* (*)();

/**
 * @brief 创建可复用的微信读书二维码登录页。
 * @param on_success 登录成功后创建的目标页面工厂。
 * @param on_cancel 用户点击返回或按返回键后创建的目标页面工厂。
 * @param on_offline 用户选择离线进入时创建的目标页面工厂。
 * @return 新建的 LVGL 页面对象；调用方负责加载页面。
 * @note 必须由 LVGL/UI 线程调用。
 */
lv_obj_t* CreateWeReadLoginScreen(WeReadScreenFactory on_success, WeReadScreenFactory on_cancel,
                                  WeReadScreenFactory on_offline = nullptr);
