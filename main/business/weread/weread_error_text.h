#pragma once

#include "weread_service.h"

namespace reader::weread {

/** @brief 将微信读书服务错误映射为可直接展示的中文提示。 */
inline const char* ErrorText(Error error) {
    switch (error) {
        case Error::kCancelled: return "操作已取消";
        case Error::kNetwork: return "网络连接失败，请检查网络后返回重试";
        case Error::kLoginQrExpired: return "登录二维码已过期，请刷新二维码后重试";
        case Error::kSessionExpired: return "登录已失效，请刷新书架或重新扫码";
        case Error::kLoginRequired: return "尚未登录微信读书";
        case Error::kProtocol: return "微信读书返回的数据无法识别";
        case Error::kStorage: return "SD 卡读写失败";
        case Error::kInvalidBook: return "无效的微信读书书籍";
        case Error::kUnavailable: return "微信读书当前无法提供这项内容";
        case Error::kUnsupportedContent: return "暂不支持下载公众号文章";
        case Error::kApiRejected: return "微信读书拒绝了文章请求，请稍后重试";
        case Error::kContentInvalid: return "文章正文无法识别，可能是微信读书页面格式已变化";
        case Error::kBusy: return "另一个微信读书下载任务正在进行，请稍后重试";
        case Error::kNone: return "";
    }
    return "微信读书请求失败，请返回后重试";
}

}  // namespace reader::weread
