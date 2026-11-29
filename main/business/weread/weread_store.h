#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace reader::weread {

// WeRead web-session cookies. Keep these values out of logs and UI strings.
struct Session {
    std::string vid;
    std::string skey;
    std::string rt;

    bool Valid() const { return !vid.empty() && !skey.empty(); }
    void Clear() { vid.clear(); skey.clear(); rt.clear(); }
};

struct RemoteBook {
    std::string book_id;
    std::string title;
    std::string author;
    std::string cover_url;
    uint32_t read_update_time = 0;
};

struct RemoteArticle {
    std::string review_id;
    std::string title;
    uint32_t create_time = 0;
};

struct RemoteProgress {
    std::string chapter_uid;
    uint32_t chapter_offset = 0;
    uint64_t update_time = 0;
    float fraction = 0.0f;
    bool has_position = false;
};

/** File-backed persistence for WeRead session, shelf, and downloaded books. */
class WeReadStore final {
public:
    /** @brief 确保 WeRead 状态目录、缓存目录和下载目录存在。 */
    bool EnsureStore() const;

    /** @brief 读取登录会话；文件不存在时成功返回空会话。 */
    bool LoadSession(Session& out) const;

    /** @brief 原子写入有效登录会话。 */
    bool SaveSession(const Session& session) const;

    /** @brief 删除登录会话；文件原本不存在也视为成功。 */
    bool ClearSession() const;

    /** @brief 读取本地书架缓存；文件不存在时成功返回空书架。 */
    bool LoadShelf(std::vector<RemoteBook>& out, bool* cache_exists = nullptr) const;

    /** @brief 校验并原子写入书架缓存。 */
    bool SaveShelf(const std::vector<RemoteBook>& shelf) const;

    /** @brief 返回指定书籍和封面 URL 对应的本地封面缓存路径。 */
    std::string CachedCoverPath(const RemoteBook& book) const;

    /** @brief 将已下载并校验的封面复制到持久缓存；失败不影响当前封面显示。 */
    bool SaveCoverCache(const RemoteBook& book, const std::string& source_path) const;

    /** @brief 返回指定书籍的缓存目录；书籍 ID 不安全时返回空字符串。 */
    std::string BookCacheDirectory(const std::string& book_id) const;

    /** @brief 删除指定书籍的离线 EPUB、封面缓存及独立缓存目录。 */
    bool ClearBookCache(const RemoteBook& book) const;

    /** 读取或原子保存指定公众号的文章目录缓存。 */
    bool LoadArticles(const std::string& account_id, std::vector<RemoteArticle>& out) const;
    bool SaveArticles(const std::string& account_id, const std::vector<RemoteArticle>& articles) const;

    /** 返回文章 EPUB 缓存路径；account/review IDs 不安全时返回空字符串。 */
    std::string ArticleEpubPath(const std::string& account_id, const std::string& review_id) const;

    /**
     * @brief 根据书名和 ID 生成 EPUB 目标路径；本方法不下载或写入文件。
     * @note 调用者负责下载 EPUB 内容并写入临时文件。
     */
    std::string LocalEpubPath(const RemoteBook& book) const;

    /**
     * @brief 将已写好的临时文件替换为目标文件，支持目标文件已存在。
     * @note 调用者负责下载、写入临时文件并验证完整性；已有目标会先备份，替换失败时尝试恢复。
     */
    bool AtomicReplace(const std::string& temporary, const std::string& destination) const;
};

}  // namespace reader::weread
