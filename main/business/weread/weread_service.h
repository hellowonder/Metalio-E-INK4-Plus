#pragma once

#include "weread_store.h"

#include <mutex>
#include <string>
#include <vector>

namespace reader::weread {

/** Per-open Web reader tokens and source chapter order used by read reports. */
struct ProgressContext {
    std::vector<std::string> chapter_uids;
    std::vector<std::string> chapter_titles;
    std::vector<uint32_t> chapter_word_counts;
    std::vector<uint32_t> chapter_indices;
    std::string psvts;
    std::string token;
    std::string pclts;
};

/** 访问微信读书服务时可能发生的错误类别。 */
enum class Error {
    kNone,
    kCancelled,
    kNetwork,
    kLoginQrExpired,
    kSessionExpired,
    kLoginRequired,
    kProtocol,
    kStorage,
    kInvalidBook,
    kUnavailable,
    kUnsupportedContent,
    kApiRejected,
    kContentInvalid,
    kBusy,
};

/** 二维码登录轮询的状态。 */
enum class LoginPoll { kWaiting, kAuthenticated, kExpired, kFailed };

/** 微信读书书架和下载流程使用的服务能力约定。 */
class IWeReadService {
public:
    virtual ~IWeReadService() = default;

    /** 请求新的扫码登录二维码；阻塞执行网络请求。 */
    virtual bool BeginLogin(std::string& qr_url, Error& error) = 0;

    /** 轮询扫码结果；成功后保存登录会话。 */
    virtual LoginPoll PollLogin(Error& error) = 0;

    /** 检查本地是否保存了有效登录会话。 */
    virtual bool IsLoggedIn() const = 0;

    /** 清除登录会话和书架缓存。 */
    virtual bool Logout() = 0;

    /** 从远端同步书架并更新本地缓存。 */
    virtual bool SyncShelf(std::vector<RemoteBook>& out, Error& error) = 0;

    /** 获取指定公众号的一页文章目录。 */
    virtual bool ListArticles(const std::string& account_id, uint32_t offset,
                              std::vector<RemoteArticle>& out, uint32_t& next_offset, Error& error) = 0;

    /** 下载公众号文章并原子缓存为 EPUB；只能由后台 worker 调用。 */
    virtual Error DownloadArticle(const std::string& account_id, const RemoteArticle& article,
                                  void (*progress)(int, const char*, void*), void* progress_user) = 0;

    /** 下载并安装 EPUB；可选回调报告本次下载阶段的 0..100%，只能由 worker 调用。 */
    virtual Error DownloadBook(const RemoteBook& book, void (*progress)(int, void*) = nullptr,
                               void* progress_user = nullptr) = 0;

    /** 读取指定书籍的远端阅读进度。 */
    virtual bool GetProgress(const std::string& book_id, RemoteProgress& out, Error& error) = 0;
    virtual bool LoadProgressContext(const std::string& book_id, ProgressContext& out, Error& error) = 0;
    virtual bool ReportProgress(const std::string& book_id, ProgressContext& context,
                                int chapter_index, uint32_t chapter_offset, int progress_percent,
                                uint32_t reading_seconds, const std::string& summary, Error& error) = 0;
};

/**
 * 微信读书 Web API 客户端，并将登录会话及书架委托给 WeReadStore 持久化。
 * 网络请求接口会阻塞，必须从后台 worker 任务调用；本地存储接口同步访问 SD 卡。
 */
class WeReadService final : public IWeReadService {
public:
    /** 获取扫码登录 UID 并生成二维码 URL。 */
    bool BeginLogin(std::string& qr_url, Error& error) override;

    /** 轮询登录 UID；登录完成后保存会话。 */
    LoginPoll PollLogin(Error& error) override;

    /** 从本地存储检查登录会话是否有效。 */
    bool IsLoggedIn() const override;

    /** 删除本地会话与书架缓存。 */
    bool Logout() override;

    /** 请求远端书架并写入本地缓存。 */
    bool SyncShelf(std::vector<RemoteBook>& out, Error& error) override;
    bool ListArticles(const std::string& account_id, uint32_t offset,
                      std::vector<RemoteArticle>& out, uint32_t& next_offset, Error& error) override;
    Error DownloadArticle(const std::string& account_id, const RemoteArticle& article,
                          void (*progress)(int, const char*, void*), void* progress_user) override;

    /** 请求指定书籍的远端阅读进度。 */
    bool GetProgress(const std::string& book_id, RemoteProgress& out, Error& error) override;
    bool LoadProgressContext(const std::string& book_id, ProgressContext& out, Error& error) override;
    bool ReportProgress(const std::string& book_id, ProgressContext& context,
                        int chapter_index, uint32_t chapter_offset, int progress_percent,
                        uint32_t reading_seconds, const std::string& summary, Error& error) override;

    /** 下载封面并跟随 WeRead/Tencent CDN 重定向；用于 302 封面 URL。 */
    bool DownloadCover(const std::string& url, const char* output_path);

    /** worker 线程下载并校验 EPUB，成功后替换本地副本；progress 回调范围为 0..100%。 */
    Error DownloadBook(const RemoteBook& book, void (*progress)(int, void*) = nullptr,
                       void* progress_user = nullptr) override;

    /** 返回最近一次操作记录的错误类别。 */
    Error LastError() const { return last_error_; }

private:
    // 列表响应解析期间保留 JSON 树；和下载串行，避免重叠的 TLS 工作集。
    static std::mutex operation_mutex_;

    /** 执行一个 HTTP 请求，必要时载入会话并统一设置请求头。 */
    bool Request(const char* method, const std::string& path, const std::string& body,
                 std::string& response, int& status, bool allow_unauthenticated = false,
                 const char* referer = nullptr, const char* epub_path = nullptr,
                 bool stream_response_to_file = false, int timeout_ms = 0);

    /** 使用缓存的章节元数据，仅为进度上报补取阅读页 psvts/token/pclts。 */
    bool LoadProgressTokens(const std::string& book_id, ProgressContext& context, Error& error);

    /** 下载微信读书章节图片；限制 HTTPS 主机并跟随受信任的 CDN 重定向。 */
    bool DownloadImage(const std::string& url, const char* referer, const char* output_path);

    /** 确保网络已连接；失败时设置 last_error_。 */
    bool EnsureNetwork();

    /** 使用刷新接口续期当前会话。 */
    bool RenewSession();

    /** 清除内存与持久化的失效会话。 */
    void ClearSession();

    /** 从响应 Set-Cookie 中更新本地会话字段，不输出凭据。 */
    bool UpdateCookies(const std::string& set_cookie);

    WeReadStore store_;
    Session session_;
    std::string login_uid_;
    Error last_error_ = Error::kNone;
};

}  // namespace reader::weread
