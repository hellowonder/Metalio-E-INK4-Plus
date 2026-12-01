#include "weread_store.h"

#include "sd_access.h"
#include "sd_paths.h"

#include <esp_log.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace reader::weread {
namespace {
constexpr const char* TAG = "WeRead";
constexpr uint32_t kSessionMagic = 0x31525357;  // WSR1
constexpr uint32_t kShelfMagic = 0x31425257;    // WRB1
constexpr uint32_t kArticleMagic = 0x31415257;  // WRA1
constexpr uint16_t kVersion = 1;
constexpr size_t kMaxShelfRecords = 4096;
constexpr size_t kMaxArticleRecords = 1024;
constexpr size_t kBookIdBytes = 64;
constexpr size_t kTitleBytes = 192;
constexpr size_t kAuthorBytes = 96;
constexpr size_t kCoverBytes = 512;

struct SessionDisk {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    char vid[64];
    char skey[384];
    char rt[384];
    uint32_t crc;
};

struct ShelfHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t record_size;
    uint32_t count;
    uint32_t crc;
};

struct ShelfDiskRecord {
    char book_id[kBookIdBytes];
    char title[kTitleBytes];
    char author[kAuthorBytes];
    char cover_url[kCoverBytes];
    uint32_t read_update_time;
};

struct ArticleHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t record_size;
    uint32_t count;
    uint32_t crc;
};

struct ArticleDiskRecord {
    char review_id[192];
    char title[256];
    uint32_t create_time;
};

uint32_t Crc(const void* data, size_t size) {
    return crc32(0, static_cast<const Bytef*>(data), static_cast<uInt>(size));
}

bool CopyString(const std::string& src, char* dst, size_t capacity) {
    if (capacity == 0 || src.size() >= capacity || src.find('\0') != std::string::npos) return false;
    std::memcpy(dst, src.data(), src.size());
    dst[src.size()] = '\0';
    return true;
}

bool SafeBookId(const std::string& value) {
    if (value.empty() || value.size() > 63) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

bool SafeReviewId(const std::string& value) {
    return !value.empty() && value.size() < 192 &&
           std::all_of(value.begin(), value.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~';
           });
}

/** Replace a file on FATFS, where rename(source, existing_destination) returns EEXIST. */
bool ReplaceTempFile(const std::string& temporary, const std::string& destination) {
    const std::string backup = destination + ".bak";
    struct stat destination_stat{};
    bool destination_exists = stat(destination.c_str(), &destination_stat) == 0;
    if (!destination_exists && errno != ENOENT) return false;

    struct stat backup_stat{};
    const bool backup_exists = stat(backup.c_str(), &backup_stat) == 0;
    if (!backup_exists && errno != ENOENT) return false;
    if (backup_exists) {
        if (destination_exists) {
            if (unlink(backup.c_str()) != 0) return false;
        } else {
            // Recover an interrupted replace that moved the old file to backup.
            if (rename(backup.c_str(), destination.c_str()) != 0) return false;
            destination_exists = true;
        }
    }

    if (!destination_exists) return rename(temporary.c_str(), destination.c_str()) == 0;
    if (rename(destination.c_str(), backup.c_str()) != 0) return false;
    if (rename(temporary.c_str(), destination.c_str()) != 0) {
        const int publish_error = errno;
        if (rename(backup.c_str(), destination.c_str()) != 0) {
            ESP_LOGW(TAG, "atomic replace failed; previous file remains in backup restore_error=%d",
                     errno);
        }
        errno = publish_error;
        return false;
    }
    if (unlink(backup.c_str()) != 0) {
        ESP_LOGW(TAG, "atomic replace succeeded but backup cleanup failed error=%d", errno);
    }
    return true;
}

bool RemoveTree(const std::string& path) {
    struct stat info{};
    if (stat(path.c_str(), &info) != 0) return errno == ENOENT;
    if (!S_ISDIR(info.st_mode)) return unlink(path.c_str()) == 0 || errno == ENOENT;
    DIR* directory = opendir(path.c_str());
    if (!directory) return false;
    bool ok = true;
    while (auto* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        if (!RemoveTree(path + "/" + name)) ok = false;
    }
    if (closedir(directory) != 0) ok = false;
    return (rmdir(path.c_str()) == 0 || errno == ENOENT) && ok;
}

bool RemoveMatchingTrees(const std::string& directory_path, const std::string& prefix) {
    DIR* directory = opendir(directory_path.c_str());
    if (!directory) return errno == ENOENT;
    bool ok = true;
    while (auto* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name == "." || name == ".." || name.compare(0, prefix.size(), prefix) != 0) continue;
        if (!RemoveTree(directory_path + "/" + name)) ok = false;
    }
    if (closedir(directory) != 0) ok = false;
    return ok;
}

bool RemoveMatchingFiles(const std::string& directory_path, const std::string& prefix,
                         const std::string& suffix) {
    DIR* directory = opendir(directory_path.c_str());
    if (!directory) return errno == ENOENT;
    bool ok = true;
    while (auto* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name.size() < prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) != 0 ||
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        if (unlink((directory_path + "/" + name).c_str()) != 0 && errno != ENOENT) ok = false;
    }
    if (closedir(directory) != 0) ok = false;
    return ok;
}

bool WriteAtomically(const std::string& path, const void* data, size_t size) {
    const std::string tmp = path + ".tmp";
    FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    bool ok = std::fwrite(data, 1, size, fp) == size && std::fflush(fp) == 0;
    if (ok) ok = fsync(fileno(fp)) == 0;
    if (std::fclose(fp) != 0) ok = false;
    if (!ok) {
        unlink(tmp.c_str());
        return false;
    }
    if (!ReplaceTempFile(tmp, path)) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}
}  // namespace

/**
 * @brief 确保 WeRead 所需的 SD 卡目录结构已经建立。
 * @return 所有目录均可用时返回 true。
 */
bool WeReadStore::EnsureStore() const {
    SdAccessTransaction transaction;
    const bool ok = transaction && SdEnsureAppLayout() && SdEnsureDir(SD_PATH_WEREAD_STATE) &&
                    SdEnsureDir(SD_PATH_WEREAD_STATE "/books") &&
                    SdEnsureDir(SD_PATH_WEREAD_STATE "/covers") && SdEnsureDir(SD_PATH_WEREAD_BOOKS);
    if (ok) ESP_LOGI(TAG, "EnsureStore ok");
    else ESP_LOGW(TAG, "EnsureStore failed: directory setup unavailable");
    return ok;
}

/**
 * @brief 从 session.bin 读取会话并校验版本、长度和 CRC。
 * @param out 输出会话；读取失败或数据无效时会保持为空。
 * @return 会话有效或文件不存在时返回 true。
 */
bool WeReadStore::LoadSession(Session& out) const {
    out.Clear();
    SdAccessTransaction transaction;
    if (!transaction) {
        ESP_LOGW(TAG, "LoadSession failed: SD transaction unavailable");
        return false;
    }
    FILE* fp = std::fopen(SD_PATH_WEREAD_STATE "/session.bin", "rb");
    if (!fp) {
        const bool missing = errno == ENOENT;
        if (missing) ESP_LOGI(TAG, "LoadSession: no saved session");
        else ESP_LOGW(TAG, "LoadSession failed: file open error=%d", errno);
        return missing;
    }
    SessionDisk disk{};
    const bool read_ok = std::fread(&disk, 1, sizeof(disk), fp) == sizeof(disk) && std::fgetc(fp) == EOF;
    std::fclose(fp);
    const uint32_t expected = Crc(&disk, offsetof(SessionDisk, crc));
    if (!read_ok || disk.magic != kSessionMagic || disk.version != kVersion || disk.crc != expected ||
        !std::memchr(disk.vid, 0, sizeof(disk.vid)) || !std::memchr(disk.skey, 0, sizeof(disk.skey)) ||
        !std::memchr(disk.rt, 0, sizeof(disk.rt))) {
        unlink((std::string(SD_PATH_WEREAD_STATE) + "/session.bin").c_str());
        ESP_LOGW(TAG, "LoadSession failed: invalid or corrupt session file");
        return false;
    }
    out.vid = disk.vid;
    out.skey = disk.skey;
    out.rt = disk.rt;
    if (!out.Valid()) out.Clear();
    ESP_LOGI(TAG, "LoadSession ok valid=%d", out.Valid() ? 1 : 0);
    return true;
}

/**
 * @brief 将会话序列化并通过临时文件原子替换 session.bin。
 * @param session 要保存的有效会话。
 * @return 参数有效且文件成功写入时返回 true。
 */
bool WeReadStore::SaveSession(const Session& session) const {
    if (!session.Valid() || session.vid.size() >= 64 || session.skey.size() >= 384 || session.rt.size() >= 384) {
        ESP_LOGI(TAG, "SaveSession rejected: invalid session fields");
        return false;
    }
    SdAccessTransaction transaction;
    if (!transaction || !SdEnsureAppLayout() || !SdEnsureDir(SD_PATH_WEREAD_STATE)) {
        ESP_LOGW(TAG, "SaveSession failed: SD transaction or directory setup");
        return false;
    }
    SessionDisk disk{};
    disk.magic = kSessionMagic;
    disk.version = kVersion;
    CopyString(session.vid, disk.vid, sizeof(disk.vid));
    CopyString(session.skey, disk.skey, sizeof(disk.skey));
    CopyString(session.rt, disk.rt, sizeof(disk.rt));
    disk.crc = Crc(&disk, offsetof(SessionDisk, crc));
    const bool ok = WriteAtomically(std::string(SD_PATH_WEREAD_STATE) + "/session.bin", &disk, sizeof(disk));
    if (ok) ESP_LOGI(TAG, "SaveSession ok");
    else ESP_LOGW(TAG, "SaveSession failed: file write or rename error=%d", errno);
    return ok;
}

/**
 * @brief 删除持久化的登录会话。
 * @return 删除成功或文件不存在时返回 true。
 */
bool WeReadStore::ClearSession() const {
    SdAccessTransaction transaction;
    if (!transaction) {
        ESP_LOGW(TAG, "ClearSession failed: SD transaction unavailable");
        return false;
    }
    const std::string path = std::string(SD_PATH_WEREAD_STATE) + "/session.bin";
    const bool ok = unlink(path.c_str()) == 0 || errno == ENOENT;
    if (ok) ESP_LOGI(TAG, "ClearSession ok");
    else ESP_LOGW(TAG, "ClearSession failed: file removal error=%d", errno);
    return ok;
}

/**
 * @brief 从 shelf.bin 读取书架并校验记录数、字段终止符和 CRC。
 * @param out 输出书籍列表；读取失败时清空。
 * @return 缓存有效或文件不存在时返回 true。
 */
bool WeReadStore::LoadShelf(std::vector<RemoteBook>& out, bool* cache_exists) const {
    out.clear();
    if (cache_exists) *cache_exists = false;
    SdAccessTransaction transaction;
    if (!transaction) {
        ESP_LOGW(TAG, "LoadShelf failed: SD transaction unavailable");
        return false;
    }
    const std::string path = std::string(SD_PATH_WEREAD_STATE) + "/shelf.bin";
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        const bool missing = errno == ENOENT;
        if (missing) ESP_LOGI(TAG, "LoadShelf: no cached shelf");
        else ESP_LOGW(TAG, "LoadShelf failed: file open error=%d", errno);
        return missing;
    }
    if (cache_exists) *cache_exists = true;
    ShelfHeader header{};
    bool ok = std::fread(&header, 1, sizeof(header), fp) == sizeof(header) && header.magic == kShelfMagic &&
              header.version == kVersion && header.record_size == sizeof(ShelfDiskRecord) &&
              header.count <= kMaxShelfRecords;
    std::vector<ShelfDiskRecord> records;
    if (ok) {
        records.resize(header.count);
        ok = header.count == 0 || std::fread(records.data(), sizeof(ShelfDiskRecord), header.count, fp) == header.count;
        ok = ok && std::fgetc(fp) == EOF;
    }
    std::fclose(fp);
    if (ok) ok = Crc(records.data(), records.size() * sizeof(ShelfDiskRecord)) == header.crc;
    if (!ok) {
        out.clear();
        ESP_LOGW(TAG, "LoadShelf failed: invalid or corrupt shelf file");
        return false;
    }
    out.reserve(records.size());
    for (const auto& record : records) {
        if (!std::memchr(record.book_id, 0, sizeof(record.book_id)) || !record.book_id[0] ||
            !std::memchr(record.title, 0, sizeof(record.title)) || !std::memchr(record.author, 0, sizeof(record.author)) ||
            !std::memchr(record.cover_url, 0, sizeof(record.cover_url))) {
            out.clear();
            ESP_LOGW(TAG, "LoadShelf failed: invalid record fields");
            return false;
        }
        out.push_back({record.book_id, record.title, record.author, record.cover_url, record.read_update_time});
    }
    ESP_LOGI(TAG, "LoadShelf ok books=%u", static_cast<unsigned>(out.size()));
    return true;
}

/**
 * @brief 校验书籍字段并原子写入 shelf.bin。
 * @param shelf 要持久化的远端书籍列表。
 * @return 记录有效且文件成功写入时返回 true。
 */
bool WeReadStore::SaveShelf(const std::vector<RemoteBook>& shelf) const {
    if (shelf.size() > kMaxShelfRecords) {
        ESP_LOGI(TAG, "SaveShelf rejected: too many books=%u", static_cast<unsigned>(shelf.size()));
        return false;
    }
    std::vector<ShelfDiskRecord> records(shelf.size());
    for (size_t i = 0; i < shelf.size(); ++i) {
        const auto& book = shelf[i];
        auto& record = records[i];
        if (!SafeBookId(book.book_id) || !CopyString(book.book_id, record.book_id, sizeof(record.book_id)) ||
            !CopyString(book.title, record.title, sizeof(record.title)) ||
            !CopyString(book.author, record.author, sizeof(record.author)) ||
            !CopyString(book.cover_url, record.cover_url, sizeof(record.cover_url))) {
            ESP_LOGI(TAG, "SaveShelf rejected: invalid book record index=%u", static_cast<unsigned>(i));
            return false;
        }
        record.read_update_time = book.read_update_time;
    }
    SdAccessTransaction transaction;
    if (!transaction || !SdEnsureAppLayout() || !SdEnsureDir(SD_PATH_WEREAD_STATE)) {
        ESP_LOGW(TAG, "SaveShelf failed: SD transaction or directory setup");
        return false;
    }
    ShelfHeader header{kShelfMagic, kVersion, sizeof(ShelfDiskRecord), static_cast<uint32_t>(records.size()),
                       Crc(records.data(), records.size() * sizeof(ShelfDiskRecord))};
    const std::string tmp = std::string(SD_PATH_WEREAD_STATE) + "/shelf.bin.tmp";
    const std::string path = std::string(SD_PATH_WEREAD_STATE) + "/shelf.bin";
    FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) {
        ESP_LOGW(TAG, "SaveShelf failed: temporary file open error=%d", errno);
        return false;
    }
    bool ok = std::fwrite(&header, 1, sizeof(header), fp) == sizeof(header) &&
              (records.empty() || std::fwrite(records.data(), sizeof(ShelfDiskRecord), records.size(), fp) == records.size()) &&
              std::fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    if (std::fclose(fp) != 0) ok = false;
    if (!ok || !ReplaceTempFile(tmp, path)) {
        unlink(tmp.c_str());
        ESP_LOGW(TAG, "SaveShelf failed: write or atomic rename error=%d", errno);
        return false;
    }
    ESP_LOGI(TAG, "SaveShelf ok books=%u", static_cast<unsigned>(shelf.size()));
    return true;
}

/** @brief 获取以 bookId 和 cover URL 校验值区分的封面缓存路径。 */
std::string WeReadStore::CachedCoverPath(const RemoteBook& book) const {
    if (!SafeBookId(book.book_id) || book.cover_url.empty()) return {};
    const uint32_t url_crc = Crc(book.cover_url.data(), book.cover_url.size());
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "-%08x.img", static_cast<unsigned>(url_crc));
    return std::string(SD_PATH_WEREAD_STATE) + "/covers/" + book.book_id + suffix;
}

/** @brief 原子保存封面文件；写入临时文件并同步到 SD 后再替换缓存。 */
bool WeReadStore::SaveCoverCache(const RemoteBook& book, const std::string& source_path) const {
    const std::string destination = CachedCoverPath(book);
    if (destination.empty() || source_path.empty()) return false;
    SdAccessTransaction transaction;
    if (!transaction || !SdEnsureAppLayout() || !SdEnsureDir(SD_PATH_WEREAD_STATE) ||
        !SdEnsureDir(SD_PATH_WEREAD_STATE "/covers")) {
        ESP_LOGW(TAG, "SaveCoverCache failed: SD directory unavailable");
        return false;
    }
    const std::string temporary = destination + ".tmp";
    FILE* input = std::fopen(source_path.c_str(), "rb");
    FILE* output = std::fopen(temporary.c_str(), "wb");
    if (!input || !output) {
        const int error = errno;
        if (input) std::fclose(input);
        if (output) std::fclose(output);
        unlink(temporary.c_str());
        ESP_LOGW(TAG, "SaveCoverCache failed: file open error=%d", error);
        return false;
    }
    std::array<uint8_t, 4096> buffer{};
    bool ok = true;
    for (;;) {
        const size_t read = std::fread(buffer.data(), 1, buffer.size(), input);
        if (read && std::fwrite(buffer.data(), 1, read, output) != read) { ok = false; break; }
        if (read < buffer.size()) {
            if (std::ferror(input)) ok = false;
            break;
        }
    }
    if (ok) ok = std::fflush(output) == 0 && fsync(fileno(output)) == 0;
    const bool input_closed = std::fclose(input) == 0;
    const bool output_closed = std::fclose(output) == 0;
    ok = ok && input_closed && output_closed;
    if (!ok || !ReplaceTempFile(temporary, destination)) {
        const int error = errno;
        unlink(temporary.c_str());
        ESP_LOGW(TAG, "SaveCoverCache failed: copy or replace error=%d", error);
        return false;
    }
    ESP_LOGI(TAG, "SaveCoverCache ok book=%s", book.book_id.c_str());
    return true;
}

/**
 * @brief 为安全的书籍 ID 生成独立缓存目录路径。
 * @param book_id 微信读书书籍 ID。
 * @return 缓存目录路径；ID 不符合允许字符集时返回空字符串。
 */
std::string WeReadStore::BookCacheDirectory(const std::string& book_id) const {
    if (!SafeBookId(book_id)) {
        ESP_LOGI(TAG, "BookCacheDirectory rejected: invalid book id");
        return {};
    }
    ESP_LOGI(TAG, "BookCacheDirectory resolved");
    return std::string(SD_PATH_WEREAD_STATE) + "/books/" + book_id;
}

bool WeReadStore::ClearBookCache(const RemoteBook& book) const {
    if (!SafeBookId(book.book_id)) return false;
    SdAccessTransaction transaction;
    if (!transaction) {
        ESP_LOGW(TAG, "ClearBookCache failed: SD transaction unavailable");
        return false;
    }
    const std::string id_suffix = "-" + book.book_id + ".epub";
    const bool epub_ok = RemoveMatchingFiles(SD_PATH_WEREAD_BOOKS, "", id_suffix);
    const bool resume_ok = RemoveMatchingTrees(SD_PATH_WEREAD_BOOKS, ".resume-" + book.book_id + "-");
    const bool cover_ok = RemoveMatchingFiles(std::string(SD_PATH_WEREAD_STATE) + "/covers",
                                               book.book_id + "-", ".img");
    const bool directory_ok = RemoveTree(BookCacheDirectory(book.book_id));
    const std::string article_dir = std::string(SD_PATH_WEREAD_BOOKS) + "/Articles/" + book.book_id;
    const bool article_dir_ok = RemoveTree(article_dir);
    const std::string article_index = std::string(SD_PATH_WEREAD_STATE) + "/articles-" + book.book_id + ".bin";
    const bool article_index_ok = unlink(article_index.c_str()) == 0 || errno == ENOENT;
    const bool ok = epub_ok && resume_ok && cover_ok && directory_ok && article_dir_ok && article_index_ok;
    if (ok) ESP_LOGI(TAG, "ClearBookCache ok book=%s", book.book_id.c_str());
    else ESP_LOGW(TAG, "ClearBookCache incomplete book=%s", book.book_id.c_str());
    return ok;
}

bool WeReadStore::LoadArticles(const std::string& account_id, std::vector<RemoteArticle>& out) const {
    out.clear();
    if (!SafeBookId(account_id)) return false;
    SdAccessTransaction transaction;
    if (!transaction) return false;
    const std::string path = std::string(SD_PATH_WEREAD_STATE) + "/articles-" + account_id + ".bin";
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) return errno == ENOENT;
    ArticleHeader header{};
    bool ok = fread(&header, 1, sizeof(header), fp) == sizeof(header) && header.magic == kArticleMagic &&
              header.version == kVersion && header.record_size == sizeof(ArticleDiskRecord) &&
              header.count <= kMaxArticleRecords;
    std::vector<ArticleDiskRecord> records;
    if (ok) {
        records.resize(header.count);
        ok = header.count == 0 || fread(records.data(), sizeof(ArticleDiskRecord), header.count, fp) == header.count;
        ok = ok && fgetc(fp) == EOF;
    }
    fclose(fp);
    if (ok) ok = Crc(records.data(), records.size() * sizeof(ArticleDiskRecord)) == header.crc;
    if (!ok) {
        ESP_LOGW(TAG, "LoadArticles failed: invalid index account=%s", account_id.c_str());
        return false;
    }
    out.reserve(records.size());
    for (const auto& record : records) {
        if (!memchr(record.review_id, 0, sizeof(record.review_id)) || !record.review_id[0] ||
            !memchr(record.title, 0, sizeof(record.title)) || !SafeReviewId(record.review_id)) {
            out.clear();
            return false;
        }
        out.push_back({record.review_id, record.title, record.create_time});
    }
    return true;
}

bool WeReadStore::SaveArticles(const std::string& account_id, const std::vector<RemoteArticle>& articles) const {
    if (!SafeBookId(account_id) || articles.size() > kMaxArticleRecords) return false;
    std::vector<ArticleDiskRecord> records(articles.size());
    for (size_t i = 0; i < articles.size(); ++i) {
        if (!SafeReviewId(articles[i].review_id) ||
            !CopyString(articles[i].review_id, records[i].review_id, sizeof(records[i].review_id)) ||
            !CopyString(articles[i].title, records[i].title, sizeof(records[i].title))) return false;
        records[i].create_time = articles[i].create_time;
    }
    SdAccessTransaction transaction;
    if (!transaction || !SdEnsureAppLayout() || !SdEnsureDir(SD_PATH_WEREAD_STATE)) return false;
    ArticleHeader header{kArticleMagic, kVersion, sizeof(ArticleDiskRecord), static_cast<uint32_t>(records.size()),
                         Crc(records.data(), records.size() * sizeof(ArticleDiskRecord))};
    std::vector<uint8_t> bytes(sizeof(header) + records.size() * sizeof(ArticleDiskRecord));
    memcpy(bytes.data(), &header, sizeof(header));
    if (!records.empty()) memcpy(bytes.data() + sizeof(header), records.data(), records.size() * sizeof(ArticleDiskRecord));
    return WriteAtomically(std::string(SD_PATH_WEREAD_STATE) + "/articles-" + account_id + ".bin",
                           bytes.data(), bytes.size());
}

std::string WeReadStore::ArticleEpubPath(const std::string& account_id, const std::string& review_id) const {
    if (!SafeBookId(account_id) || !SafeReviewId(review_id)) return {};
    return std::string(SD_PATH_WEREAD_BOOKS) + "/Articles/" + account_id + "/" + review_id + ".epub";
}

/**
 * @brief 生成下载 EPUB 的目标路径，并清理文件名中的非法字符；不执行下载或写入。
 * @param book 用于生成文件名的书籍信息。
 * @return EPUB 目标路径；书籍 ID 不安全时返回空字符串。
 * @note 调用者负责将下载内容写入临时文件，并在验证完整后调用 AtomicReplace。
 */
std::string WeReadStore::LocalEpubPath(const RemoteBook& book) const {
    if (!SafeBookId(book.book_id)) {
        ESP_LOGI(TAG, "LocalEpubPath rejected: invalid book id");
        return {};
    }
    std::string title = book.title;
    for (char& c : title) if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
    while (!title.empty() && (title.back() == '.' || title.back() == ' ')) title.pop_back();
    if (title.empty()) title = "WeRead";
    const size_t prefix = SdUtf8PrefixLength(title.c_str(), SD_FILE_NAME_MAX_BYTES - book.book_id.size() - 6);
    title.resize(prefix);
    ESP_LOGI(TAG, "LocalEpubPath resolved");
    return std::string(SD_PATH_WEREAD_BOOKS) + "/" + title + "-" + book.book_id + ".epub";
}

/**
 * @brief 在 SD 访问事务内用已写好的临时文件替换目标文件，并处理目标已存在的情况。
 * @param temporary 已完整写入的临时文件路径。
 * @param destination 最终目标文件路径。
 * @return 新文件发布成功时返回 true。
 * @note FATFS 不支持 rename 覆盖；已有目标会先移至同目录备份，发布失败时尝试回滚。
 *       本方法不负责下载或写入临时文件；调用者应先验证下载内容完整性。
 */
bool WeReadStore::AtomicReplace(const std::string& temporary, const std::string& destination) const {
    SdAccessTransaction transaction;
    if (!transaction) {
        ESP_LOGW(TAG, "AtomicReplace failed: SD transaction unavailable");
        return false;
    }
    if (temporary.empty() || destination.empty() || temporary == destination) {
        ESP_LOGI(TAG, "AtomicReplace rejected: invalid paths");
        return false;
    }

    struct stat destination_stat{};
    bool destination_exists = stat(destination.c_str(), &destination_stat) == 0;
    if (!destination_exists && errno != ENOENT) {
        ESP_LOGW(TAG, "AtomicReplace failed: destination stat error=%d", errno);
        return false;
    }
    if (destination_exists && !S_ISREG(destination_stat.st_mode)) {
        ESP_LOGI(TAG, "AtomicReplace rejected: destination is not a regular file");
        return false;
    }

    // FATFS rename() reports EEXIST when the destination exists. Use a short,
    // deterministic backup name in the same directory so it fits beside long EPUB names.
    const size_t slash = destination.find_last_of('/');
    const std::string directory = slash == std::string::npos ? "" : destination.substr(0, slash + 1);
    char backup_name[24];
    std::snprintf(backup_name, sizeof(backup_name), ".wr-repl-%08x.bak",
                  static_cast<unsigned>(Crc(destination.data(), destination.size())));
    const std::string backup = directory + backup_name;
    if (temporary == backup) {
        ESP_LOGI(TAG, "AtomicReplace rejected: temporary path collides with backup path");
        return false;
    }

    struct stat backup_stat{};
    const bool backup_exists = stat(backup.c_str(), &backup_stat) == 0;
    if (!backup_exists && errno != ENOENT) {
        ESP_LOGW(TAG, "AtomicReplace failed: backup stat error=%d", errno);
        return false;
    }
    if (backup_exists) {
        if (!S_ISREG(backup_stat.st_mode)) {
            ESP_LOGI(TAG, "AtomicReplace rejected: backup path is not a regular file");
            return false;
        }
        if (!destination_exists) {
            // Recover a prior operation interrupted after moving the old file aside.
            if (rename(backup.c_str(), destination.c_str()) != 0) {
                ESP_LOGW(TAG, "AtomicReplace failed: unable to restore previous backup error=%d", errno);
                return false;
            }
            destination_exists = true;
            ESP_LOGI(TAG, "AtomicReplace restored backup from interrupted operation");
        } else if (unlink(backup.c_str()) != 0) {
            ESP_LOGW(TAG, "AtomicReplace failed: stale backup cleanup error=%d", errno);
            return false;
        }
    }

    if (!destination_exists) {
        const bool ok = rename(temporary.c_str(), destination.c_str()) == 0;
        if (ok) ESP_LOGI(TAG, "AtomicReplace new destination published");
        else ESP_LOGW(TAG, "AtomicReplace failed: publish rename error=%d", errno);
        return ok;
    }

    if (rename(destination.c_str(), backup.c_str()) != 0) {
        ESP_LOGW(TAG, "AtomicReplace failed: backup rename error=%d", errno);
        return false;
    }
    if (rename(temporary.c_str(), destination.c_str()) != 0) {
        const bool restored = rename(backup.c_str(), destination.c_str()) == 0;
        if (restored) ESP_LOGW(TAG, "AtomicReplace publish failed; previous destination restored");
        else ESP_LOGW(TAG, "AtomicReplace publish failed; previous file remains in backup, restore error=%d", errno);
        return false;
    }

    if (unlink(backup.c_str()) != 0)
        ESP_LOGW(TAG, "AtomicReplace published but backup cleanup failed error=%d", errno);
    else
        ESP_LOGI(TAG, "AtomicReplace existing destination replaced");
    return true;
}

}  // namespace reader::weread
