#include "weread_service.h"
#include "book_library.h"
#include "epub_document.h"
#include "sd_access.h"
#include "sd_paths.h"
#include "infra/diagnostics/firmware_memory.h"
#include <zlib.h>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_rom_md5.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <ctime>
#include <functional>
#include <mutex>
#include <memory>
#include <mbedtls/md.h>
#include <strings.h>
#include <string_view>
#include <unordered_map>

// 微信读书将章节内容拆成带签名的编码分片返回。本文件负责校验和解码分片、
// 转换为本地 EPUB，并实现阅读进度上报。
namespace reader::weread {
namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
// 下载回调使用下载任务自己的 0..100% 进度；章节传输最多报告到 90%，
// 剩余部分用于 EPUB 打包、校验和原子安装。
constexpr int kChapterTransferProgressEndPercent = 90;

// 保存远端章节标识及顺序，用于生成 EPUB，也用于将本地阅读位置映射回微信读书。
struct Chapter {
    std::string uid, title;
    uint32_t word_count = 0;
    uint32_t chapter_index = UINT32_MAX;
    bool paid = false;
};
std::mutex download_mutex;

/** 将 ID 放入 URL 路径或 JSON 请求体之前进行字符校验。 */
bool SafeBookId(std::string_view id) {
    return !id.empty() && id.size() <= 63 &&
           std::all_of(id.begin(), id.end(), [](unsigned char c) {
               return std::isalnum(c) || c == '-' || c == '_';
           });
}

/** 读取 API 错误码；兼容服务端使用的两种字段拼写。 */
int ApiErrorCode(const cJSON* root) {
    auto* value = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    if (!value) value = cJSON_GetObjectItemCaseSensitive(root, "errCode");
    if (cJSON_IsNumber(value)) return value->valueint;
    if (cJSON_IsString(value) && value->valuestring) return std::atoi(value->valuestring);
    return 0;
}

/** 将整数格式化为小写十六进制，可指定补零宽度。 */
std::string Hex(unsigned n, int width = 0) {
    char out[16];
    snprintf(out, sizeof(out), "%0*x", width, n);
    return out;
}

/** MD5 辅助函数，用于生成阅读器 ID 和校验章节分片内容。 */
std::string Digest(std::string_view value) {
    md5_context_t context;
    uint8_t digest[16];
    esp_rom_md5_init(&context);
    esp_rom_md5_update(&context, value.data(), value.size());
    esp_rom_md5_final(digest, &context);
    std::string out;
    for (auto byte : digest)
        out += Hex(byte, 2);
    return out;
}

/** 增量计算续传目录标识，避免把整份目录拼成一个大字符串。 */
std::string ResumeSignature(const std::string& book_id, const std::vector<Chapter>& chapters) {
    md5_context_t context;
    uint8_t digest[16];
    esp_rom_md5_init(&context);
    const auto update = [&](const void* data, size_t size) {
        if (size) esp_rom_md5_update(&context, data, size);
    };
    update(book_id.data(), book_id.size());
    const std::string count = std::to_string(chapters.size());
    update(count.data(), count.size());
    for (const auto& chapter : chapters) {
        update(chapter.uid.data(), chapter.uid.size());
        update("\0", 1);
        update(chapter.title.data(), chapter.title.size());
        update("\0", 1);
    }
    esp_rom_md5_final(digest, &context);
    std::string out;
    for (auto byte : digest) out += Hex(byte, 2);
    return out;
}

// 将书籍或章节 ID 转换为 Web 阅读接口要求的不透明 ID。数字 ID 按每组九位编码；
// 其他 ID 按字节编码。摘要片段用于标识格式并提供校验信息。
std::string ReaderId(const std::string &id) {
    const auto hash = Digest(id);
    const bool numeric = id.find_first_not_of("0123456789") == std::string::npos;
    std::string out = hash.substr(0, 3) + (numeric ? "32" : "42") + hash.substr(30);
    if (numeric) {
        for (size_t i = 0; i < id.size(); i += 9) {
            if (i) out += 'g';
            auto chunk = Hex(strtoul(id.substr(i, 9).c_str(), nullptr, 10));
            out += Hex(chunk.size(), 2) + chunk;
        }
    } else {
        std::string bytes;
        for (unsigned char c : id)
            bytes += Hex(c);
        out += Hex(bytes.size(), 2) + bytes;
    }
    if (out.size() < 20) out += hash.substr(0, 20 - out.size());
    return out + Digest(out).substr(0, 3);
}

/** 构造获取单个章节内容分片所需的签名请求体。 */
std::string ContentRequest(const std::string &book, const std::string &chapter, const std::string &token) {
    auto now = time(nullptr);
    if (now < 1600000000) return {};
    if (ReaderId(std::to_string(now)) == token) ++now;
    const auto pc = ReaderId(std::to_string(now));
    unsigned r = esp_random() % 10000;
    const auto random = std::to_string(r * r);
    auto query = "b=" + book + "&c=" + chapter + "&ct=" + std::to_string(now) + "&pc=" + pc +
                 "&prevChapter=false&ps=" + token + "&r=" + random + "&sc=1&st=0";
    uint32_t a = 0x15051505, b = a;
    for (size_t i = query.size(); i > 1; i -= 2) {
        a ^= uint32_t(query[i - 1]) << ((query.size() - i + 1) % 30);
        b ^= uint32_t(query[i - 2]) << ((i - 1) % 30);
    }
    return "{\"b\":\"" + book + "\",\"c\":\"" + chapter + "\",\"ct\":" + std::to_string(now) + ",\"pc\":\"" +
           pc + "\",\"ps\":\"" + token + "\",\"r\":" + random +
           ",\"sc\":1,\"st\":0,\"prevChapter\":\"false\",\"s\":\"" + Hex((a & 0x7fffffff) + (b & 0x7fffffff)) +
           "\"}";
}

/**
 * 还原微信读书章节分片的字节排列，并解码 URL 安全的 Base64 内容。
 * 调用方会先校验各分片开头的 MD5，再合并分片内容。
 */
bool Decode(std::string &data) {
    if (data.size() < 5) return false;
    data.erase(0, 1);
    std::vector<size_t> swaps;
    const size_t length = data.size();
    if (length < 11)
        swaps = {0, 2};
    else {
        const size_t tail = std::min<size_t>(4, (length + 9) / 10);
        std::string digits;
        for (size_t i = 0; i < tail; ++i) {
            unsigned value = static_cast<unsigned char>(data[length - 1 - i]), spread = 0;
            for (unsigned bit = 0; bit < 8; ++bit)
                spread |= ((value >> bit) & 1) << (2 * bit);
            digits += std::to_string(spread);
        }
        const size_t modulus = length - tail - 2, step = std::to_string(modulus).size();
        for (size_t i = 0; swaps.size() < 10 && i + step < digits.size(); i += step) {
            for (size_t j : {i, i + 1})
                swaps.push_back(strtoul(digits.substr(j, step).c_str(), nullptr, 10) % modulus);
        }
    }
    if (swaps.empty()) return false;
    for (size_t i = swaps.size(); i >= 2; i -= 2)
        for (size_t delta : {1, 0})
            std::swap(data[swaps[i - 1] + delta], data[swaps[i - 2] + delta]);
    uint32_t accumulator = 0;
    unsigned bits = 0;
    size_t written = 0;
    for (unsigned char c : data) {
        unsigned n;
        if (c >= 'A' && c <= 'Z')
            n = c - 'A';
        else if (c >= 'a' && c <= 'z')
            n = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            n = c - '0' + 52;
        else if (c == '-' || c == '+')
            n = 62;
        else if (c == '_' || c == '/')
            n = 63;
        else if (c == '=' || isspace(c))
            continue;
        else
            return false;
        accumulator = (accumulator << 6) | n;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            data[written++] = accumulator >> bits;
        }
    }
    data.resize(written);
    return written && bits != 6;
}

/** 转义文本，供下载章节时生成 XHTML 片段使用。 */
std::string Xml(std::string_view value) {
    std::string result;
    for (unsigned char c : value) {
        if (c == '&')
            result += "&amp;";
        else if (c == '<')
            result += "&lt;";
        else if (c == '>')
            result += "&gt;";
        else if (c >= 32 || c == '\n' || c == '\t' || c == '\r')
            result += c;
    }
    return result;
}

/** 按 JavaScript 的 encodeURIComponent 规则对单个值进行百分号编码。 */
std::string UrlEncode(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' || c == '\'' ||
            c == '(' || c == ')') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

/** 对 JSON 字符串进行转义，保留 UTF-8 字节序列。 */
std::string JsonEscape(std::string_view value) {
    std::string out;
    for (unsigned char c : value) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            static constexpr char hex[] = "0123456789abcdef";
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 0x0f];
        } else out += static_cast<char>(c);
    }
    return out;
}

/** 根据本客户端的 User-Agent 生成 Web 阅读器使用的 appId。 */
std::string WebAppId() {
    constexpr std::string_view ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/135.0 Safari/537.36";
    std::string prefix;
    size_t start = 0;
    for (int i = 0; i < 12 && start < ua.size(); ++i) {
        const auto end = ua.find(' ', start);
        const auto length = (end == ua.npos ? ua.size() : end) - start;
        prefix += char('0' + length % 10);
        if (end == ua.npos) break;
        start = end + 1;
    }
    uint32_t hash = 0;
    for (unsigned char c : ua) hash = (131 * hash + c) & 0x7fffffff;
    return "wb" + prefix + "h" + std::to_string(hash);
}

/**
 * 流式读取 chapterInfos。目录响应可能有上百 KB，完整 cJSON 树会在 ESP32
 * 内部堆上放大数倍并触发 OOM；这里只保留当前对象需要的字段。
 */
class TocJsonReader {
public:
    TocJsonReader(std::string_view text, std::vector<Chapter>& chapters)
        : p_(text.data()), end_(text.data() + text.size()), chapters_(chapters) {}

    bool Parse(int& error_code) {
        error_code_ = 0;
        SkipSpace();
        if (!ParseValue(nullptr, {}, 0)) return false;
        SkipSpace();
        error_code = error_code_;
        return p_ == end_;
    }

private:
    struct Frame {
        std::string uid, title;
        uint32_t word_count = 0;
        uint32_t chapter_index = UINT32_MAX;
        bool paid = false;
        bool has_uid = false;
    };

    void SkipSpace() {
        while (p_ < end_ && std::isspace(static_cast<unsigned char>(*p_))) ++p_;
    }

    bool ParseValue(Frame* frame, const std::string& key, int depth) {
        if (depth > 32 || p_ >= end_) return false;
        if (*p_ == '{') return ParseObject(depth + 1);
        if (*p_ == '[') return ParseArray(depth + 1);
        std::string value;
        bool quoted = false;
        if (*p_ == '"') {
            if (!ParseString(value)) return false;
            quoted = true;
        } else if (*p_ == 't') {
            if (end_ - p_ < 4 || std::string_view(p_, 4) != "true") return false;
            value = "true";
            p_ += 4;
        } else if (*p_ == 'f') {
            if (end_ - p_ < 5 || std::string_view(p_, 5) != "false") return false;
            value = "false";
            p_ += 5;
        } else if (*p_ == 'n') {
            if (end_ - p_ < 4 || std::string_view(p_, 4) != "null") return false;
            p_ += 4;
            return true;
        } else if (!ParseNumber(value)) {
            return false;
        }
        return frame ? Assign(*frame, key, value, quoted) : true;
    }

    bool ParseObject(int depth) {
        if (*p_++ != '{') return false;
        Frame frame;
        SkipSpace();
        if (p_ < end_ && *p_ == '}') {
            ++p_;
            return Finish(frame);
        }
        for (;;) {
            std::string key;
            if (!ParseString(key)) return false;
            SkipSpace();
            if (p_ >= end_ || *p_++ != ':') return false;
            SkipSpace();
            if (!ParseValue(&frame, key, depth)) return false;
            SkipSpace();
            if (p_ < end_ && *p_ == ',') {
                ++p_;
                SkipSpace();
                continue;
            }
            if (p_ < end_ && *p_ == '}') {
                ++p_;
                return Finish(frame);
            }
            return false;
        }
    }

    bool ParseArray(int depth) {
        if (*p_++ != '[') return false;
        SkipSpace();
        if (p_ < end_ && *p_ == ']') {
            ++p_;
            return true;
        }
        for (;;) {
            if (!ParseValue(nullptr, {}, depth)) return false;
            SkipSpace();
            if (p_ < end_ && *p_ == ',') {
                ++p_;
                SkipSpace();
                continue;
            }
            if (p_ < end_ && *p_ == ']') {
                ++p_;
                return true;
            }
            return false;
        }
    }

    bool ParseNumber(std::string& out) {
        const char* start = p_;
        if (p_ < end_ && *p_ == '-') ++p_;
        while (p_ < end_ && std::isdigit(static_cast<unsigned char>(*p_))) ++p_;
        if (p_ < end_ && *p_ == '.') {
            ++p_;
            while (p_ < end_ && std::isdigit(static_cast<unsigned char>(*p_))) ++p_;
        }
        if (p_ < end_ && (*p_ == 'e' || *p_ == 'E')) {
            ++p_;
            if (p_ < end_ && (*p_ == '+' || *p_ == '-')) ++p_;
            while (p_ < end_ && std::isdigit(static_cast<unsigned char>(*p_))) ++p_;
        }
        if (p_ == start) return false;
        out.assign(start, p_);
        return true;
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7f) {
            out += static_cast<char>(cp);
        } else if (cp <= 0x7ff) {
            out += static_cast<char>(0xc0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        } else if (cp <= 0xffff) {
            out += static_cast<char>(0xe0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        }
    }

    bool ParseHex4(uint32_t& value) {
        if (end_ - p_ < 4) return false;
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = *p_++;
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool ParseString(std::string& out) {
        out.clear();
        if (p_ >= end_ || *p_++ != '"') return false;
        while (p_ < end_) {
            const unsigned char c = static_cast<unsigned char>(*p_++);
            if (c == '"') return true;
            if (c < 0x20) return false;
            if (c != '\\') {
                out += static_cast<char>(c);
                continue;
            }
            if (p_ >= end_) return false;
            const char escape = *p_++;
            switch (escape) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(cp)) return false;
                    if (cp >= 0xd800 && cp <= 0xdbff && end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                        p_ += 2;
                        uint32_t low = 0;
                        if (!ParseHex4(low) || low < 0xdc00 || low > 0xdfff) return false;
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    static uint32_t ParseU32(const std::string& value) {
        if (value.empty()) return 0;
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
        return end && *end == '\0' ? static_cast<uint32_t>(parsed) : 0;
    }

    bool Assign(Frame& frame, const std::string& key, const std::string& value, bool quoted) {
        if (key == "errcode" || key == "errCode") {
            error_code_ = std::atoi(value.c_str());
        } else if (key == "chapterUid") {
            if (value.empty() || value.size() > 32 ||
                value.find_first_not_of("0123456789") != std::string::npos) return false;
            frame.uid = value;
            frame.has_uid = true;
        } else if (key == "title" && quoted) {
            frame.title = value;
        } else if (key == "wordCount") {
            frame.word_count = ParseU32(value);
        } else if (key == "chapterIdx") {
            frame.chapter_index = ParseU32(value);
        } else if (key == "paid") {
            frame.paid = value == "true" || (!quoted && value != "false" && std::atoi(value.c_str()) != 0) ||
                         (quoted && std::atoi(value.c_str()) != 0);
        }
        return true;
    }

    bool Finish(const Frame& frame) {
        if (!frame.has_uid) return true;
        chapters_.push_back({frame.uid, frame.title.empty() ? frame.uid : frame.title, frame.word_count,
                             frame.chapter_index, frame.paid});
        return true;
    }

    const char* p_;
    const char* end_;
    std::vector<Chapter>& chapters_;
    int error_code_ = 0;
};

bool ParseTocJson(std::string_view text, std::vector<Chapter>& chapters, int* error_code = nullptr) {
    chapters.clear();
    int code = 0;
    TocJsonReader reader(text, chapters);
    if (!reader.Parse(code)) {
        chapters.clear();
        return false;
    }
    if (error_code) *error_code = code;
    return true;
}

/**
 * 用于写入未压缩 EPUB 条目的简易 ZIP 写入器。
 *
 * 阅读器需要 ZIP 格式的 EPUB。这里将条目直接存储而不压缩，避开此前导致
 * book_open 任务栈溢出的 minizip 写入路径。调用方先写入临时文件并校验，
 * 再原子替换正式缓存文件。
 */
struct Archive {
    struct Entry { std::string name; uint32_t crc; uint32_t size; uint32_t offset; };
    FILE* file = nullptr;
    std::vector<Entry> entries;
    ~Archive() {
        if (file) fclose(file);
    }
    /** 以小端序写入 ZIP 整数；ZIP 二进制字段均采用小端序。 */
    static bool Put16(FILE* out, uint16_t value) {
        const unsigned char bytes[] = {static_cast<unsigned char>(value), static_cast<unsigned char>(value >> 8)};
        return fwrite(bytes, 1, sizeof(bytes), out) == sizeof(bytes);
    }
    static bool Put32(FILE* out, uint32_t value) {
        const unsigned char bytes[] = {static_cast<unsigned char>(value), static_cast<unsigned char>(value >> 8),
                                       static_cast<unsigned char>(value >> 16), static_cast<unsigned char>(value >> 24)};
        return fwrite(bytes, 1, sizeof(bytes), out) == sizeof(bytes);
    }
    bool Begin(const char* path) { file = fopen(path, "wb"); return file != nullptr; }
    /** 写入一个 ZIP 本地文件头及对应的未压缩条目内容。 */
    bool Add(const std::string &name, const std::string &bytes) {
        if (!file || name.size() > UINT16_MAX || bytes.size() > UINT32_MAX || entries.size() >= UINT16_MAX) return false;
        const long position = ftell(file);
        if (position < 0 || static_cast<unsigned long>(position) > UINT32_MAX) return false;
        const auto crc = crc32(0, reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(bytes.size()));
        if (!Put32(file, 0x04034b50) || !Put16(file, 20) || !Put16(file, 0) || !Put16(file, 0) ||
            !Put16(file, 0) || !Put16(file, 0) || !Put32(file, crc) || !Put32(file, bytes.size()) ||
            !Put32(file, bytes.size()) || !Put16(file, name.size()) || !Put16(file, 0) ||
            fwrite(name.data(), 1, name.size(), file) != name.size() ||
            fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size()) return false;
        entries.push_back({name, static_cast<uint32_t>(crc), static_cast<uint32_t>(bytes.size()),
                           static_cast<uint32_t>(position)});
        return true;
    }
    /** 以两次顺序读取的方式归档磁盘文件，避免将大图片整体载入堆内存。 */
    bool AddFile(const std::string& name, const char* path) {
        if (!file || !path || name.size() > UINT16_MAX || entries.size() >= UINT16_MAX) return false;
        std::unique_ptr<FILE, decltype(&fclose)> input(fopen(path, "rb"), fclose);
        if (!input || fseek(input.get(), 0, SEEK_END) != 0) return false;
        const long length = ftell(input.get());
        if (length < 0 || static_cast<unsigned long>(length) > UINT32_MAX || fseek(input.get(), 0, SEEK_SET) != 0)
            return false;
        uLong crc = crc32(0, Z_NULL, 0);
        unsigned char buffer[1024];
        size_t remaining = static_cast<size_t>(length);
        while (remaining) {
            const size_t wanted = std::min(remaining, sizeof(buffer));
            const size_t got = fread(buffer, 1, wanted, input.get());
            if (got != wanted) return false;
            crc = crc32(crc, buffer, static_cast<uInt>(got));
            remaining -= got;
        }
        const long position = ftell(file);
        if (position < 0 || static_cast<unsigned long>(position) > UINT32_MAX ||
            fseek(input.get(), 0, SEEK_SET) != 0) return false;
        const auto size = static_cast<uint32_t>(length);
        if (!Put32(file, 0x04034b50) || !Put16(file, 20) || !Put16(file, 0) || !Put16(file, 0) ||
            !Put16(file, 0) || !Put16(file, 0) || !Put32(file, crc) || !Put32(file, size) || !Put32(file, size) ||
            !Put16(file, name.size()) || !Put16(file, 0) || fwrite(name.data(), 1, name.size(), file) != name.size())
            return false;
        remaining = size;
        while (remaining) {
            const size_t wanted = std::min(remaining, sizeof(buffer));
            const size_t got = fread(buffer, 1, wanted, input.get());
            if (got != wanted || fwrite(buffer, 1, got, file) != got) return false;
            remaining -= got;
        }
        entries.push_back({name, static_cast<uint32_t>(crc), size, static_cast<uint32_t>(position)});
        return true;
    }
    /** 写入中央目录和结束记录，然后刷新并关闭文件。 */
    bool Close() {
        if (!file) return false;
        const long central_start = ftell(file);
        if (central_start < 0 || static_cast<unsigned long>(central_start) > UINT32_MAX) return false;
        for (const auto& entry : entries) {
            if (!Put32(file, 0x02014b50) || !Put16(file, 20) || !Put16(file, 20) || !Put16(file, 0) ||
                !Put16(file, 0) || !Put16(file, 0) || !Put16(file, 0) || !Put32(file, entry.crc) ||
                !Put32(file, entry.size) || !Put32(file, entry.size) || !Put16(file, entry.name.size()) ||
                !Put16(file, 0) || !Put16(file, 0) || !Put16(file, 0) || !Put16(file, 0) ||
                !Put32(file, 0) || !Put32(file, entry.offset) ||
                fwrite(entry.name.data(), 1, entry.name.size(), file) != entry.name.size()) return false;
        }
        const long end = ftell(file);
        if (end < central_start || static_cast<unsigned long>(end) > UINT32_MAX) return false;
        const auto central_size = static_cast<uint32_t>(end - central_start);
        const bool ok = Put32(file, 0x06054b50) && Put16(file, 0) && Put16(file, 0) &&
                        Put16(file, entries.size()) && Put16(file, entries.size()) && Put32(file, central_size) &&
                        Put32(file, central_start) && Put16(file, 0) && fflush(file) == 0;
        const bool closed = fclose(file) == 0;
        file = nullptr;
        return ok && closed;
    }
};
struct TempFile {
    std::string path;
    TempFile() = default;
    explicit TempFile(std::string value) : path(std::move(value)) {}
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    TempFile(TempFile&& other) noexcept : path(std::move(other.path)) { other.path.clear(); }
    TempFile& operator=(TempFile&& other) noexcept {
        if (this != &other) {
            remove(path.c_str());
            path = std::move(other.path);
            other.path.clear();
        }
        return *this;
    }
    /** 无论下载在哪条提前返回路径结束，都删除未完成的临时文件。 */
    ~TempFile() { if (!path.empty()) remove(path.c_str()); }
};

struct ImageFormat { const char* extension; const char* media_type; };

/** 依据文件头识别常见图片格式；不根据服务端 URL 或 Content-Type 猜测格式。 */
bool DetectImageFormat(const char* path, ImageFormat& format) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path, "rb"), fclose);
    if (!file) return false;
    unsigned char header[12]{};
    const size_t size = fread(header, 1, sizeof(header), file.get());
    static constexpr unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (size >= sizeof(png) && memcmp(header, png, sizeof(png)) == 0) {
        format = {"png", "image/png"};
        return true;
    }
    if (size >= 3 && header[0] == 0xff && header[1] == 0xd8 && header[2] == 0xff) {
        format = {"jpg", "image/jpeg"};
        return true;
    }
    if (size >= 6 && (memcmp(header, "GIF87a", 6) == 0 || memcmp(header, "GIF89a", 6) == 0)) {
        format = {"gif", "image/gif"};
        return true;
    }
    return false;
}

size_t FileSize(const char* path);
bool CopyFile(const char* source, const char* destination);

/** 读取小文件；超过 max_bytes 视为无效，避免异常状态文件占用堆内存。 */
bool ReadSmallTextFile(const std::string& path, std::string& out, size_t max_bytes) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    if (!file) return false;
    out.clear();
    std::array<char, 256> buffer{};
    for (;;) {
        const size_t got = fread(buffer.data(), 1, buffer.size(), file.get());
        if (got) {
            if (out.size() + got > max_bytes) return false;
            out.append(buffer.data(), got);
        }
        if (got < buffer.size()) {
            if (ferror(file.get())) return false;
            break;
        }
    }
    return true;
}

bool WriteSmallTextFile(const std::string& path, const std::string& text) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "wb"), fclose);
    if (!file) return false;
    return fwrite(text.data(), 1, text.size(), file.get()) == text.size() && fflush(file.get()) == 0;
}

bool IsRegularFile(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

/** 微信读书在章节 token 失效时可能以 HTTP 200 返回一个空对象。 */
bool FileIsEmptyJsonObject(const char* path) {
    std::string text;
    if (!ReadSmallTextFile(path, text, 32)) return false;
    const char* p = text.c_str();
    while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p++ != '{') return false;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p++ != '}') return false;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
    return *p == '\0';
}

/** 流式章节响应也可能是较小的 JSON 错误对象；返回其中的 API 错误码。 */
int FileApiErrorCode(const char* path) {
    if (FileSize(path) > 4096) return 0;
    std::string text;
    if (!ReadSmallTextFile(path, text, 4096)) return 0;
    Json json(cJSON_Parse(text.c_str()), cJSON_Delete);
    return ApiErrorCode(json.get());
}

/** 断点续传缓存中记录的正文图片；文件名相对于当前书籍的续传目录。 */
struct CachedImage {
    std::string href;
    std::string media_type;
    std::string filename;
};

/** 每行格式：EPUB 内路径<TAB>媒体类型<TAB>缓存文件名。 */
bool ParseCachedImages(const std::string& text, std::vector<CachedImage>& images) {
    images.clear();
    size_t begin = 0;
    while (begin < text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) end = text.size();
        if (end > begin) {
            const std::string line = text.substr(begin, end - begin);
            const size_t first = line.find('\t');
            const size_t second = first == std::string::npos ? std::string::npos : line.find('\t', first + 1);
            if (first == std::string::npos || second == std::string::npos) return false;
            CachedImage image;
            image.href = line.substr(0, first);
            image.media_type = line.substr(first + 1, second - first - 1);
            image.filename = line.substr(second + 1);
            if (!image.href.starts_with("images/") || image.media_type.empty() || image.filename.empty() ||
                image.filename.find('/') != std::string::npos || image.filename.find('\\') != std::string::npos)
                return false;
            images.push_back(std::move(image));
        }
        begin = end + 1;
    }
    return true;
}

std::string CachedChapterXhtmlPath(const std::string& dir, size_t index) {
    return dir + "/c" + std::to_string(index + 1) + ".xhtml";
}
std::string CachedChapterImagesPath(const std::string& dir, size_t index) {
    return dir + "/c" + std::to_string(index + 1) + ".images";
}
std::string CachedChapterDonePath(const std::string& dir, size_t index) {
    return dir + "/c" + std::to_string(index + 1) + ".done";
}

/** 已完成章节必须同时具备正文、图片清单和最后写入的完成标记。 */
bool LoadCachedChapter(const std::string& dir, size_t index, std::vector<CachedImage>& images) {
    const auto xhtml = CachedChapterXhtmlPath(dir, index);
    const auto meta = CachedChapterImagesPath(dir, index);
    const auto done = CachedChapterDonePath(dir, index);
    if (!IsRegularFile(done) || FileSize(xhtml.c_str()) == 0 || !IsRegularFile(xhtml) || !IsRegularFile(meta)) {
        return false;
    }
    std::string text;
    if (!ReadSmallTextFile(meta, text, 16 * 1024) || !ParseCachedImages(text, images)) return false;
    for (const auto& image : images) {
        const auto path = dir + "/" + image.filename;
        if (!IsRegularFile(path) || FileSize(path.c_str()) == 0) return false;
    }
    return true;
}

bool SaveCachedChapter(const std::string& dir, size_t index, const std::string& xhtml_path,
                       const std::vector<CachedImage>& images) {
    std::string meta;
    for (const auto& image : images) {
        meta += image.href;
        meta += '\t';
        meta += image.media_type;
        meta += '\t';
        meta += image.filename;
        meta += '\n';
    }
    const auto meta_path = CachedChapterImagesPath(dir, index);
    const auto xhtml = CachedChapterXhtmlPath(dir, index);
    const auto done = CachedChapterDonePath(dir, index);
    remove(done.c_str());
    if (!WriteSmallTextFile(meta_path, meta) || !CopyFile(xhtml_path.c_str(), xhtml.c_str())) return false;
    return WriteSmallTextFile(done, "1\n");
}

void RemoveCachedChapter(const std::string& dir, size_t index) {
    std::vector<CachedImage> images;
    std::string text;
    if (ReadSmallTextFile(CachedChapterImagesPath(dir, index), text, 16 * 1024) &&
        ParseCachedImages(text, images)) {
        for (const auto& image : images) remove((dir + "/" + image.filename).c_str());
    }
    remove(CachedChapterXhtmlPath(dir, index).c_str());
    remove(CachedChapterImagesPath(dir, index).c_str());
    remove(CachedChapterDonePath(dir, index).c_str());
}

void RemoveResumeCache(const std::string& dir, size_t chapter_count) {
    for (size_t i = 0; i < chapter_count; ++i) RemoveCachedChapter(dir, i);
    rmdir(dir.c_str());
}

/** 验证分片头部的 MD5；校验对象是头部之后的编码载荷。 */
bool ValidateShardFile(const char* path, const char** failure_reason = nullptr) {
    if (failure_reason) *failure_reason = "unknown";
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path, "rb"), fclose);
    if (!file) { if (failure_reason) *failure_reason = "open_failed"; return false; }
    if (fseek(file.get(), 0, SEEK_END) != 0) {
        if (failure_reason) *failure_reason = "seek_failed";
        return false;
    }
    const long length = ftell(file.get());
    if (length <= 32) { if (failure_reason) *failure_reason = "too_short"; return false; }
    if (fseek(file.get(), 0, SEEK_SET) != 0) {
        if (failure_reason) *failure_reason = "seek_failed";
        return false;
    }
    char expected[33]{};
    if (fread(expected, 1, 32, file.get()) != 32) {
        if (failure_reason) *failure_reason = "header_read_failed";
        return false;
    }
    for (int i = 0; i < 32; ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(expected[i]))) {
            if (failure_reason) *failure_reason = "header_not_hex";
            return false;
        }
    }
    md5_context_t md5;
    uint8_t digest[16];
    esp_rom_md5_init(&md5);
    if (fseek(file.get(), 32, SEEK_SET) != 0) {
        if (failure_reason) *failure_reason = "payload_seek_failed";
        return false;
    }
    std::array<uint8_t, 1024> buffer{};
    for (;;) {
        const size_t got = fread(buffer.data(), 1, buffer.size(), file.get());
        if (got) esp_rom_md5_update(&md5, buffer.data(), got);
        if (got < buffer.size()) {
            if (ferror(file.get())) {
                if (failure_reason) *failure_reason = "payload_read_failed";
                return false;
            }
            break;
        }
    }
    esp_rom_md5_final(digest, &md5);
    for (size_t i = 0; i < sizeof(digest); ++i) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02x", digest[i]);
        if (std::tolower(static_cast<unsigned char>(expected[i * 2])) != hex[0] ||
            std::tolower(static_cast<unsigned char>(expected[i * 2 + 1])) != hex[1]) {
            if (failure_reason) *failure_reason = "md5_mismatch";
            return false;
        }
    }
    if (failure_reason) *failure_reason = "ok";
    return true;
}

/** 将校验过的分片载荷追加到编码临时文件，并丢弃整段内容的首字符。 */
bool AppendShardPayload(const char* shard_path, FILE* encoded, bool& skip_first) {
    std::unique_ptr<FILE, decltype(&fclose)> input(fopen(shard_path, "rb"), fclose);
    if (!input || fseek(input.get(), 32, SEEK_SET) != 0) return false;
    std::array<uint8_t, 1024> buffer{};
    for (;;) {
        const size_t got = fread(buffer.data(), 1, buffer.size(), input.get());
        if (got) {
            size_t offset = 0;
            if (skip_first) { skip_first = false; offset = 1; }
            if (got > offset && fwrite(buffer.data() + offset, 1, got - offset, encoded) != got - offset) return false;
        }
        if (got < buffer.size()) return !ferror(input.get());
    }
}

/** 反转 WeRead 对 Base64 文本执行的少量位置交换。 */
bool ReverseShardSwaps(const char* encoded_path) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(encoded_path, "r+b"), fclose);
    if (!file || fseek(file.get(), 0, SEEK_END) != 0) return false;
    const long signed_length = ftell(file.get());
    if (signed_length < 4) return false;
    const size_t length = static_cast<size_t>(signed_length);
    const size_t tail_len = std::min<size_t>(4, (length + 9) / 10);
    uint8_t tail[4]{};
    if (fseek(file.get(), static_cast<long>(length - tail_len), SEEK_SET) != 0 ||
        fread(tail, 1, tail_len, file.get()) != tail_len) return false;
    std::string digits;
    for (size_t i = tail_len; i > 0; --i) {
        unsigned spread = 0;
        for (unsigned bit = 0; bit < 8; ++bit)
            spread |= ((tail[i - 1] >> bit) & 1U) << (2U * bit);
        digits += std::to_string(spread);
    }
    const size_t modulus = length - tail_len - 2;
    if (!modulus) return false;
    const size_t step = std::to_string(modulus).size();
    std::array<size_t, 10> swaps{};
    size_t count = 0;
    for (size_t i = 0; count < swaps.size() && i + step < digits.size(); i += step) {
        swaps[count++] = std::strtoul(digits.substr(i, step).c_str(), nullptr, 10) % modulus;
        if (count < swaps.size())
            swaps[count++] = std::strtoul(digits.substr(i + 1, step).c_str(), nullptr, 10) % modulus;
    }
    if (!count || (count & 1U)) return false;
    for (size_t pair = count; pair >= 2; pair -= 2) {
        for (int delta = 1; delta >= 0; --delta) {
            const size_t left = swaps[pair - 1] + static_cast<size_t>(delta);
            const size_t right = swaps[pair - 2] + static_cast<size_t>(delta);
            if (left >= length || right >= length) continue;
            uint8_t a = 0, b = 0;
            if (fseek(file.get(), static_cast<long>(left), SEEK_SET) != 0 || fread(&a, 1, 1, file.get()) != 1 ||
                fseek(file.get(), static_cast<long>(right), SEEK_SET) != 0 || fread(&b, 1, 1, file.get()) != 1 ||
                fseek(file.get(), static_cast<long>(left), SEEK_SET) != 0 || fwrite(&b, 1, 1, file.get()) != 1 ||
                fseek(file.get(), static_cast<long>(right), SEEK_SET) != 0 || fwrite(&a, 1, 1, file.get()) != 1)
                return false;
        }
        if (pair == 2) break;
    }
    return fflush(file.get()) == 0;
}

/** 流式解码 URL-safe Base64，将章节原始字节写入磁盘文件。 */
bool DecodeBase64File(const char* encoded_path, const char* decoded_path) {
    std::unique_ptr<FILE, decltype(&fclose)> input(fopen(encoded_path, "rb"), fclose);
    std::unique_ptr<FILE, decltype(&fclose)> output(fopen(decoded_path, "wb"), fclose);
    if (!input || !output) return false;
    uint32_t accumulator = 0;
    unsigned bits = 0;
    size_t written = 0;
    std::array<uint8_t, 1024> in{};
    std::array<uint8_t, 768> out{};
    size_t out_used = 0;
    for (;;) {
        const size_t got = fread(in.data(), 1, in.size(), input.get());
        for (size_t i = 0; i < got; ++i) {
            const unsigned char c = in[i];
            unsigned value;
            if (c >= 'A' && c <= 'Z') value = c - 'A';
            else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
            else if (c >= '0' && c <= '9') value = c - '0' + 52;
            else if (c == '-' || c == '+') value = 62;
            else if (c == '_' || c == '/') value = 63;
            else if (c == '=' || std::isspace(c)) continue;
            else return false;
            accumulator = (accumulator << 6) | value;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out[out_used++] = static_cast<uint8_t>(accumulator >> bits);
                ++written;
                if (out_used == out.size()) {
                    if (fwrite(out.data(), 1, out_used, output.get()) != out_used) return false;
                    out_used = 0;
                }
            }
        }
        if (got < in.size()) {
            if (ferror(input.get())) return false;
            break;
        }
    }
    if (bits == 6 || !written) return false;
    return (!out_used || fwrite(out.data(), 1, out_used, output.get()) == out_used) && fflush(output.get()) == 0;
}

/** 校验、拼接并流式解码一个章节的多个签名分片。 */
bool DecodeShardFiles(const std::vector<std::string>& shards, const char* encoded_path, const char* decoded_path) {
    std::unique_ptr<FILE, decltype(&fclose)> encoded(fopen(encoded_path, "wb"), fclose);
    if (!encoded || shards.empty()) return false;
    bool skip_first = true;
    for (size_t index = 0; index < shards.size(); ++index) {
        const auto& path = shards[index];
        const char* reason = nullptr;
        if (!ValidateShardFile(path.c_str(), &reason)) {
            ESP_LOGW("WeRead", "chapter shard rejected part=%u file_bytes=%u reason=%s",
                     static_cast<unsigned>(index), static_cast<unsigned>(FileSize(path.c_str())), reason);
            return false;
        }
        if (!AppendShardPayload(path.c_str(), encoded.get(), skip_first)) {
            ESP_LOGW("WeRead", "chapter shard append failed part=%u file_bytes=%u",
                     static_cast<unsigned>(index), static_cast<unsigned>(FileSize(path.c_str())));
            return false;
        }
    }
    if (fclose(encoded.release()) != 0) {
        ESP_LOGW("WeRead", "chapter shard encoded file close failed");
        return false;
    }
    if (!ReverseShardSwaps(encoded_path)) {
        ESP_LOGW("WeRead", "chapter shard swap reversal failed encoded_bytes=%u",
                 static_cast<unsigned>(FileSize(encoded_path)));
        return false;
    }
    if (!DecodeBase64File(encoded_path, decoded_path)) {
        ESP_LOGW("WeRead", "chapter shard base64 decode failed encoded_bytes=%u",
                 static_cast<unsigned>(FileSize(encoded_path)));
        return false;
    }
    remove(encoded_path);
    return true;
}

/** 拷贝磁盘文件；用于服务器直接返回完整 EPUB 的分支。 */
bool CopyFile(const char* source, const char* destination) {
    std::unique_ptr<FILE, decltype(&fclose)> input(fopen(source, "rb"), fclose);
    std::unique_ptr<FILE, decltype(&fclose)> output(fopen(destination, "wb"), fclose);
    if (!input || !output) return false;
    std::array<uint8_t, 1024> buffer{};
    for (;;) {
        const size_t got = fread(buffer.data(), 1, buffer.size(), input.get());
        if (got && fwrite(buffer.data(), 1, got, output.get()) != got) return false;
        if (got < buffer.size()) return !ferror(input.get()) && fflush(output.get()) == 0;
    }
}

bool FileStartsWith(const char* path, std::string_view prefix) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path, "rb"), fclose);
    if (!file) return false;
    std::array<char, 8> bytes{};
    return prefix.size() <= bytes.size() && fread(bytes.data(), 1, prefix.size(), file.get()) == prefix.size() &&
           std::string_view(bytes.data(), prefix.size()) == prefix;
}

/** 只读取文件开头判断是否含有 HTML 标记，避免将解码后的整章载入内存。 */
bool FileLooksLikeHtml(const char* path) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path, "rb"), fclose);
    if (!file) return false;
    std::array<char, 512> head{};
    const size_t got = fread(head.data(), 1, head.size(), file.get());
    return std::find(head.begin(), head.begin() + got, '<') != head.begin() + got;
}

/** 读取临时章节文件大小，用于安全诊断日志，不读取文件正文。 */
size_t FileSize(const char* path) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path, "rb"), fclose);
    if (!file || fseek(file.get(), 0, SEEK_END) != 0) return 0;
    const long size = ftell(file.get());
    return size < 0 ? 0 : static_cast<size_t>(size);
}

std::string HtmlAttribute(std::string_view tag, std::string_view wanted) {
    size_t position = 0;
    while (position < tag.size() && !std::isspace(static_cast<unsigned char>(tag[position]))) ++position;
    while (position < tag.size()) {
        while (position < tag.size() && (std::isspace(static_cast<unsigned char>(tag[position])) ||
                                         tag[position] == '/')) ++position;
        const size_t name_begin = position;
        while (position < tag.size() && !std::isspace(static_cast<unsigned char>(tag[position])) &&
               tag[position] != '=' && tag[position] != '/') ++position;
        if (position == name_begin) break;
        std::string name(tag.substr(name_begin, position - name_begin));
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        while (position < tag.size() && std::isspace(static_cast<unsigned char>(tag[position]))) ++position;
        if (position == tag.size() || tag[position] != '=') continue;
        ++position;
        while (position < tag.size() && std::isspace(static_cast<unsigned char>(tag[position]))) ++position;
        if (position == tag.size()) break;
        const char quote = tag[position] == '"' || tag[position] == '\'' ? tag[position++] : 0;
        const size_t value_begin = position;
        if (quote) {
            while (position < tag.size() && tag[position] != quote) ++position;
        } else {
            while (position < tag.size() && !std::isspace(static_cast<unsigned char>(tag[position])) &&
                   tag[position] != '/') ++position;
        }
        const auto value = tag.substr(value_begin, position - value_begin);
        if (quote && position < tag.size()) ++position;
        if (name == wanted) return DecodeHtmlEntities(std::string(value));
    }
    return {};
}

/**
 * 将解码后的 WeRead XHTML 清理成 EPUB XHTML。只保留常用语义标签及安全链接，
 * 图片由 image_resolver 下载并改写成本地 EPUB 路径；正文按文件流处理。
 */
class ChapterXhtmlSanitizer {
public:
    using ImageResolver = std::function<bool(const std::string&, std::string&)>;
    ChapterXhtmlSanitizer(FILE* input, FILE* output, std::string title, ImageResolver image_resolver,
                          bool article_body_only = false)
        : input_(input), output_(output), title_(std::move(title)), image_resolver_(std::move(image_resolver)),
          article_body_only_(article_body_only) {}

    const char* FailureReason() const { return failure_reason_; }
    bool ArticleBodyFound() const { return content_started_; }
    unsigned OversizedTagCount() const { return oversized_tag_count_; }

    bool Convert() {
        if (!input_ || !output_) return Fail("input_output_unavailable");
        if (!Write("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                   "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>") ||
            !WriteXmlText(title_) || !Write("</title><link rel=\"stylesheet\" type=\"text/css\" "
                                            "href=\"styles.css\"/></head><body>"))
            return Fail("xhtml_header_write");
        std::array<char, 1024> buffer;
        size_t used = 0, cursor = 0;
        while (!content_finished_) {
            if (cursor == used) {
                used = fread(buffer.data(), 1, buffer.size(), input_);
                if (ferror(input_)) return Fail("html_read");
                if (!used) break;
                cursor = 0;
            }
            const char c = buffer[cursor++];
            if (!raw_end_.empty()) {
                // JavaScript and CSS are raw text until the matching end tag.
                if (raw_match_ == raw_end_.size() &&
                    (c == '>' || c == '/' || std::isspace(static_cast<unsigned char>(c)))) {
                    raw_end_ = {};
                    raw_match_ = 0;
                    in_tag_ = c != '>';
                } else if (raw_match_ < raw_end_.size() &&
                           std::tolower(static_cast<unsigned char>(c)) == raw_end_[raw_match_]) {
                    ++raw_match_;
                } else {
                    raw_match_ = c == '<' ? 1 : 0;
                }
                continue;
            }
            if (comment_) {
                comment_tail_.push_back(c);
                if (comment_tail_.size() > 3) comment_tail_.erase(0, comment_tail_.size() - 3);
                if (comment_tail_ == "-->") { comment_ = false; comment_tail_.clear(); }
                continue;
            }
            if (in_tag_) {
                if (c == '>' && !quote_) {
                    if (!ProcessTag()) return Fail("tag_processing");
                    tag_.clear(); in_tag_ = false; tag_truncated_ = false;
                } else {
                    if (tag_.size() < kMaxHtmlTagBytes) tag_.push_back(c);
                    else if (!tag_truncated_) {
                        tag_truncated_ = true;
                        ++oversized_tag_count_;
                    }
                    if (tag_.size() == 3 && tag_ == "!--") {
                        comment_ = true;
                        in_tag_ = false;
                        tag_.clear();
                        continue;
                    }
                    if (quote_ && c == quote_) quote_ = 0;
                    else if (!quote_ && (c == '\'' || c == '"')) quote_ = c;
                }
                continue;
            }
            if (c == '<') { in_tag_ = true; tag_.clear(); tag_truncated_ = false; quote_ = 0; continue; }
            if (skip_depth_ || (article_body_only_ && !content_started_)) continue;
            if (!EntityChar(c)) return Fail("text_write");
        }
        if (in_tag_) return Fail("truncated_tag");
        if (!entity_.empty() && !FlushEntity()) return Fail("entity_write");
        while (!element_stack_.empty()) {
            if (!Write("</" + element_stack_.back() + ">")) return Fail("xhtml_close_tag_write");
            element_stack_.pop_back();
        }
        if (!Write("</body></html>") || fflush(output_) != 0) return Fail("xhtml_finalize");
        if (!has_text_ && !has_image_)
            return Fail(article_body_only_ && !content_started_ ? "article_body_not_found" : "empty_article_body");
        return true;
    }

private:
    static constexpr size_t kMaxHtmlTagBytes = 8192;

    bool Fail(const char* reason) {
        failure_reason_ = reason;
        return false;
    }
    static bool Allowed(std::string_view name) {
        static constexpr std::string_view tags[] = {
            "p", "div", "br", "hr", "h1", "h2", "h3", "h4", "h5", "h6", "blockquote", "pre",
            "strong", "b", "em", "i", "u", "s", "sub", "sup", "ruby", "rt", "rp", "ul", "ol",
            "li", "dl", "dt", "dd", "table", "thead", "tbody", "tfoot", "tr", "td", "th", "a", "span", "img"};
        return std::find(std::begin(tags), std::end(tags), name) != std::end(tags);
    }
    static bool Void(std::string_view name) { return name == "br" || name == "hr"; }
    static bool SafeHref(std::string_view value) {
        return value.starts_with("#") || value.starts_with("https://") || value.starts_with("http://") ||
               value.starts_with("mailto:");
    }
    bool Write(std::string_view value) {
        if (value.empty()) return true;
        if (fwrite(value.data(), 1, value.size(), output_) != value.size()) return false;
        return true;
    }
    bool WriteXmlText(std::string_view value) {
        for (unsigned char c : value) {
            if (c == '&') { if (!Write("&amp;")) return false; }
            else if (c == '<') { if (!Write("&lt;")) return false; }
            else if (c == '>') { if (!Write("&gt;")) return false; }
            else if (c >= 32 || c == '\n' || c == '\t' || c == '\r') {
                const char byte = static_cast<char>(c);
                if (fwrite(&byte, 1, 1, output_) != 1) return false;
            }
        }
        return true;
    }
    bool EntityChar(char c) {
        if (!entity_.empty()) {
            if (c == ';') {
                entity_.push_back(c);
                const auto decoded = DecodeHtmlEntities(entity_);
                entity_.clear();
                if (HasVisible(decoded)) has_text_ = true;
                return WriteXmlText(decoded);
            }
            if (entity_.size() < 18 && c != '<' && c != '&' && !std::isspace(static_cast<unsigned char>(c))) {
                entity_.push_back(c);
                return true;
            }
            if (!FlushEntity()) return false;
        }
        if (c == '&') { entity_ = "&"; return true; }
        if (static_cast<unsigned char>(c) >= 32 || c == '\n' || c == '\t' || c == '\r') {
            if (!std::isspace(static_cast<unsigned char>(c))) has_text_ = true;
            return WriteXmlText(std::string_view(&c, 1));
        }
        return true;
    }
    bool FlushEntity() {
        const auto decoded = DecodeHtmlEntities(entity_);
        entity_.clear();
        if (HasVisible(decoded)) has_text_ = true;
        return WriteXmlText(decoded);
    }
    bool HasVisible(std::string_view value) const {
        return std::any_of(value.begin(), value.end(), [](unsigned char c) { return !std::isspace(c); });
    }
    bool ProcessTag() {
        std::string_view raw(tag_);
        size_t pos = 0;
        while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
        bool closing = pos < raw.size() && raw[pos] == '/';
        if (closing) ++pos;
        while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) ++pos;
        const size_t begin = pos;
        while (pos < raw.size() && (std::isalnum(static_cast<unsigned char>(raw[pos])) || raw[pos] == ':' ||
                                    raw[pos] == '-' || raw[pos] == '_')) ++pos;
        if (begin == pos) return true;
        std::string name(raw.substr(begin, pos - begin));
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const auto colon = name.find(':');
        if (colon != std::string::npos) name.erase(0, colon + 1);
        const auto last = raw.find_last_not_of(" \t\r\n");
        const bool self_closing = last != std::string_view::npos && raw[last] == '/';
        if (!closing && (name == "script" || name == "style")) {
            if (!self_closing) raw_end_ = name == "script" ? "</script" : "</style";
            return true;
        }
        if (skip_depth_) {
            if (name == skip_name_) {
                if (closing) --skip_depth_;
                else if (!self_closing) ++skip_depth_;
                if (!skip_depth_) skip_name_.clear();
            }
            return true;
        }
        if (article_body_only_) {
            if (!content_started_) {
                if (!closing && name == "div" &&
                    (HtmlAttribute(raw, "id") == "js_content" ||
                     HtmlAttribute(raw, "class").find("rich_media_content") != std::string::npos)) {
                    content_started_ = true;
                    content_depth_ = 1;
                } else {
                    return true;
                }
            } else if (content_finished_) {
                return true;
            } else if (name == "div") {
                if (closing) {
                    if (content_depth_ > 0) --content_depth_;
                    if (content_depth_ == 0) content_finished_ = true;
                } else if (!self_closing) {
                    ++content_depth_;
                }
            }
        }
        if (!closing && name == "head") {
            if (!self_closing) { skip_name_ = name; skip_depth_ = 1; }
            return true;
        }
        if (name == "html" || name == "body" || name == "head" || name.empty()) return true;
        if (!Allowed(name)) return true;
        if (closing) {
            auto found = std::find(element_stack_.rbegin(), element_stack_.rend(), name);
            if (found == element_stack_.rend()) return true;
            while (!element_stack_.empty()) {
                const bool matching = element_stack_.back() == name;
                if (!Write("</" + element_stack_.back() + ">")) return false;
                element_stack_.pop_back();
                if (matching) break;
            }
            return true;
        }
        if (name == "img") {
            auto src = HtmlAttribute(raw, "src");
            if (src.empty()) src = HtmlAttribute(raw, "data-src");
            const auto alt = HtmlAttribute(raw, "alt");
            std::string local_href;
            if (!src.empty() && image_resolver_ && image_resolver_(src, local_href)) {
                has_image_ = true;
                if (!Write("<img src=\"") || !WriteXmlAttr(local_href) || !Write("\"")) return false;
                if (!alt.empty() && (!Write(" alt=\"") || !WriteXmlAttr(alt) || !Write("\""))) return false;
                return Write("/>");
            }
            return alt.empty() || (HasVisible(alt) && (has_text_ = true, WriteXmlText(alt)));
        }
        if (!Write("<" + name)) return false;
        if (name == "a") {
            const auto href = HtmlAttribute(raw, "href");
            if (!href.empty() && SafeHref(href) && (!Write(" href=\"") || !WriteXmlAttr(href) || !Write("\"")))
                return false;
        } else if (name == "td" || name == "th") {
            for (const char* attr : {"colspan", "rowspan"}) {
                const auto value = HtmlAttribute(raw, attr);
                if (!value.empty() && NumericAttribute(value) &&
                    (!Write(" ") || !Write(attr) || !Write("=\"") || !Write(value) || !Write("\""))) return false;
            }
        }
        const bool empty = Void(name) || self_closing;
        if (!Write(empty ? "/>" : ">")) return false;
        if (!empty) element_stack_.push_back(name);
        return true;
    }
    bool WriteXmlAttr(std::string_view value) {
        for (unsigned char c : value) {
            if (c == '&') { if (!Write("&amp;")) return false; }
            else if (c == '"') { if (!Write("&quot;")) return false; }
            else if (c == '<') { if (!Write("&lt;")) return false; }
            else if (c >= 32 || c == '\t') {
                const char byte = static_cast<char>(c);
                if (fwrite(&byte, 1, 1, output_) != 1) return false;
            }
        }
        return true;
    }
    static bool NumericAttribute(std::string_view value) {
        if (value.empty() || value.size() > 2) return false;
        return std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c); });
    }

    FILE* input_ = nullptr;
    FILE* output_ = nullptr;
    std::string title_;
    ImageResolver image_resolver_;
    std::string tag_, entity_, skip_name_, comment_tail_;
    std::vector<std::string> element_stack_;
    std::string_view raw_end_;
    size_t raw_match_ = 0;
    char quote_ = 0;
    unsigned skip_depth_ = 0;
    unsigned oversized_tag_count_ = 0;
    bool in_tag_ = false, comment_ = false, has_text_ = false, has_image_ = false;
    bool article_body_only_ = false, content_started_ = false, content_finished_ = false;
    bool tag_truncated_ = false;
    unsigned content_depth_ = 0;
    const char* failure_reason_ = "unknown";
};

/** 将纯文本章节按换行流式转换成 XHTML 段落，不在堆上保存整章。 */
bool PlainTextToXhtml(const char* source, const char* destination, const std::string& title) {
    std::unique_ptr<FILE, decltype(&fclose)> input(fopen(source, "rb"), fclose);
    std::unique_ptr<FILE, decltype(&fclose)> output(fopen(destination, "wb"), fclose);
    if (!input || !output) return false;
    const std::string prefix = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                               "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>" + Xml(title) +
                               "</title><link rel=\"stylesheet\" type=\"text/css\" href=\"styles.css\"/>"
                               "</head><body>";
    if (fwrite(prefix.data(), 1, prefix.size(), output.get()) != prefix.size()) return false;
    bool in_paragraph = false;
    bool has_text = false;
    std::array<unsigned char, 1024> buffer{};
    for (;;) {
        const size_t got = fread(buffer.data(), 1, buffer.size(), input.get());
        for (size_t i = 0; i < got; ++i) {
            const unsigned char c = buffer[i];
            if (c == '\r') continue;
            if (!in_paragraph) {
                if (c == '\n') continue;
                if (fwrite("<p>", 1, 3, output.get()) != 3) return false;
                in_paragraph = true;
            }
            if (c == '\n') {
                if (fwrite("</p>", 1, 4, output.get()) != 4) return false;
                in_paragraph = false;
            } else {
                const auto escaped = Xml(std::string_view(reinterpret_cast<const char*>(&buffer[i]), 1));
                if (!escaped.empty() && fwrite(escaped.data(), 1, escaped.size(), output.get()) != escaped.size())
                    return false;
                if (!std::isspace(c)) has_text = true;
            }
        }
        if (got < buffer.size()) {
            if (ferror(input.get())) return false;
            break;
        }
    }
    if (in_paragraph && fwrite("</p>", 1, 4, output.get()) != 4) return false;
    return has_text && fwrite("</body></html>", 1, 14, output.get()) == 14 && fflush(output.get()) == 0;
}
} // namespace

namespace {
constexpr uint32_t kTocContextMagic = 0x31585457;  // WTX1
constexpr uint16_t kTocContextVersion = 2;

std::string TocContextPath(const std::string& book_id) {
    WeReadStore store;
    const std::string dir = store.BookCacheDirectory(book_id);
    return dir.empty() ? std::string{} : dir + "/toc-context.bin";
}

bool SaveChapterContext(const std::string& book_id, const std::vector<Chapter>& chapters) {
    if (chapters.empty() || chapters.size() > 100000) return false;
    const std::string path = TocContextPath(book_id);
    if (path.empty()) return false;
    const std::string directory = path.substr(0, path.rfind('/'));
    if (!SdEnsureDir(directory.c_str())) return false;
    const std::string temporary = path + ".tmp";
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(temporary.c_str(), "wb"), fclose);
    if (!file) return false;
    const uint32_t magic = kTocContextMagic;
    const uint16_t version = kTocContextVersion;
    const uint16_t reserved = 0;
    const uint32_t count = static_cast<uint32_t>(chapters.size());
    bool ok = fwrite(&magic, sizeof(magic), 1, file.get()) == 1 &&
              fwrite(&version, sizeof(version), 1, file.get()) == 1 &&
              fwrite(&reserved, sizeof(reserved), 1, file.get()) == 1 &&
              fwrite(&count, sizeof(count), 1, file.get()) == 1;
    for (const auto& chapter : chapters) {
        const uint32_t uid_length = static_cast<uint32_t>(chapter.uid.size());
        const uint32_t title_length = static_cast<uint32_t>(chapter.title.size());
        ok = ok && uid_length <= 32 && title_length <= 512 &&
             fwrite(&uid_length, sizeof(uid_length), 1, file.get()) == 1 &&
             fwrite(chapter.uid.data(), 1, uid_length, file.get()) == uid_length &&
             fwrite(&title_length, sizeof(title_length), 1, file.get()) == 1 &&
             (title_length == 0 || fwrite(chapter.title.data(), 1, title_length, file.get()) == title_length) &&
             fwrite(&chapter.word_count, sizeof(chapter.word_count), 1, file.get()) == 1 &&
             fwrite(&chapter.chapter_index, sizeof(chapter.chapter_index), 1, file.get()) == 1;
        if (!ok) break;
    }
    ok = ok && fflush(file.get()) == 0;
    file.reset();
    if (!ok) {
        remove(temporary.c_str());
        return false;
    }
    WeReadStore store;
    if (!store.AtomicReplace(temporary, path)) {
        remove(temporary.c_str());
        return false;
    }
    ESP_LOGI("WeRead", "saved chapter context cache book=%s chapters=%u", book_id.c_str(),
             static_cast<unsigned>(chapters.size()));
    return true;
}

bool LoadChapterContext(const std::string& book_id, ProgressContext& out) {
    const std::string path = TocContextPath(book_id);
    if (path.empty()) return false;
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    if (!file) return false;
    uint32_t magic = 0, count = 0;
    uint16_t version = 0, reserved = 0;
    if (fread(&magic, sizeof(magic), 1, file.get()) != 1 || fread(&version, sizeof(version), 1, file.get()) != 1 ||
        fread(&reserved, sizeof(reserved), 1, file.get()) != 1 || fread(&count, sizeof(count), 1, file.get()) != 1 ||
        magic != kTocContextMagic || version != kTocContextVersion || count == 0 || count > 100000) {
        return false;
    }
    out = {};
    out.chapter_uids.reserve(count);
    out.chapter_word_counts.reserve(count);
    out.chapter_indices.reserve(count);
    out.chapter_titles.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t uid_length = 0, title_length = 0, word_count = 0, chapter_index = 0;
        if (fread(&uid_length, sizeof(uid_length), 1, file.get()) != 1 || uid_length == 0 || uid_length > 32) {
            out = {};
            return false;
        }
        std::string uid(uid_length, '\0');
        if (fread(uid.data(), 1, uid_length, file.get()) != uid_length ||
            uid.find_first_not_of("0123456789") != std::string::npos ||
            fread(&title_length, sizeof(title_length), 1, file.get()) != 1 || title_length > 512) {
            out = {};
            return false;
        }
        std::string title(title_length, '\0');
        if ((title_length && fread(title.data(), 1, title_length, file.get()) != title_length) ||
            fread(&word_count, sizeof(word_count), 1, file.get()) != 1 ||
            fread(&chapter_index, sizeof(chapter_index), 1, file.get()) != 1) {
            out = {};
            return false;
        }
        out.chapter_uids.push_back(std::move(uid));
        out.chapter_titles.push_back(std::move(title));
        out.chapter_word_counts.push_back(word_count);
        out.chapter_indices.push_back(chapter_index);
    }
    ESP_LOGI("WeRead", "loaded chapter context cache book=%s chapters=%u", book_id.c_str(),
             static_cast<unsigned>(out.chapter_uids.size()));
    return true;
}

bool ExtractReaderTokens(const std::string& response, ProgressContext& out) {
    // Reader HTML 将初始状态嵌在 JavaScript 中，并非直接返回 JSON。
    // 这里只提取带引号的标量令牌；不要记录令牌值。
    auto extract = [&](const char* key, std::string& value, bool string_required) {
        const std::string needle = std::string("\"") + key + "\"";
        auto pos = response.find(needle);
        if (pos == std::string::npos) return false;
        pos = response.find(':', pos + needle.size());
        if (pos == std::string::npos) return false;
        ++pos;
        while (pos < response.size() && std::isspace(static_cast<unsigned char>(response[pos]))) ++pos;
        if (pos == response.size()) return false;
        if (response[pos] == '"') {
            const size_t start = ++pos;
            bool escaped = false;
            for (; pos < response.size(); ++pos) {
                if (escaped) { escaped = false; continue; }
                if (response[pos] == '\\') { escaped = true; continue; }
                if (response[pos] == '"') break;
            }
            if (pos == response.size() || pos - start > 256) return false;
            value = response.substr(start, pos - start);
            return !value.empty();
        }
        if (string_required) return false;
        const size_t start = pos;
        while (pos < response.size() && response[pos] != ',' && response[pos] != '}' &&
               response[pos] != ']' && !std::isspace(static_cast<unsigned char>(response[pos]))) ++pos;
        if (pos == start || pos - start > 32) return false;
        value = response.substr(start, pos - start);
        return value != "null";
    };
    if (!extract("psvts", out.psvts, true) || !extract("token", out.token, true)) return false;
    extract("pclts", out.pclts, false);
    return true;
}
}  // namespace

/**
 * 获取进度上报所需的当前目录和 Web 阅读器令牌。
 * 此函数会阻塞执行网络请求，必须由阅读器准备 worker 调用。
 */
bool WeReadService::LoadProgressTokens(const std::string& book_id, ProgressContext& context, Error& error) {
    error = Error::kNone;
    if (!SafeBookId(book_id) || context.chapter_uids.empty()) {
        error = last_error_ = Error::kProtocol;
        return false;
    }
    const auto path = "/web/reader/" + ReaderId(book_id) + "k" + ReaderId(context.chapter_uids.front());
    const auto referer = "https://weread.qq.com" + path;
    std::string response;
    int status = 0;
    bool requested = false;
    for (int attempt = 1; attempt <= 2; ++attempt) {
        response.clear();
        status = 0;
        if (Request("GET", path, {}, response, status, false, referer.c_str(), nullptr, false, 5000)) {
            requested = true;
            break;
        }
        if (last_error_ == Error::kNetwork && attempt < 2) {
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        break;
    }
    if (!requested || status != 200) {
        if (status == 401) ClearSession();
        error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
        ESP_LOGW("WeRead", "progress tokens reader request failed book=%s status=%d error=%d",
                 book_id.c_str(), status, static_cast<int>(error));
        return false;
    }
    if (!ExtractReaderTokens(response, context)) {
        ESP_LOGW("WeRead", "progress tokens missing book=%s bytes=%u", book_id.c_str(),
                 static_cast<unsigned>(response.size()));
        error = last_error_ = Error::kProtocol;
        return false;
    }
    ESP_LOGI("WeRead", "progress tokens ready book=%s psvts_len=%u token_present=1 pclts_present=%d",
             book_id.c_str(), static_cast<unsigned>(context.psvts.size()), context.pclts.empty() ? 0 : 1);
    return true;
}

bool WeReadService::LoadProgressContext(const std::string& book_id, ProgressContext& out, Error& error) {
    out = {};
    error = Error::kNone;
    if (!SafeBookId(book_id)) { error = last_error_ = Error::kInvalidBook; return false; }
    // 已下载书籍使用落盘的章节元数据；位置映射不再依赖每次打开都请求 158KB 目录。
    if (LoadChapterContext(book_id, out)) {
        error = Error::kNone;
        return true;
    }
    std::string response;
    int status = 0;
    if (!Request("POST", "/web/book/chapterInfos", "{\"bookIds\":[\"" + book_id + "\"]}",
                 response, status) || status != 200) {
        if (status == 401) ClearSession();
        error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
        ESP_LOGW("WeRead", "progress context TOC request failed book=%s status=%d error=%d",
                 book_id.c_str(), status, static_cast<int>(error));
        return false;
    }
    std::vector<Chapter> chapters;
    int toc_error = 0;
    if (!ParseTocJson(response, chapters, &toc_error) || chapters.empty()) {
        if (toc_error == -2012) {
            ClearSession();
            error = last_error_ = Error::kSessionExpired;
            out = {};
            return false;
        }
        error = last_error_ = Error::kProtocol;
        ESP_LOGW("WeRead", "progress context: invalid chapter list bytes=%u api_error=%d",
                 static_cast<unsigned>(response.size()), toc_error);
        return false;
    }
    out.chapter_uids.reserve(chapters.size());
    out.chapter_titles.reserve(chapters.size());
    for (const auto& chapter : chapters) {
        out.chapter_uids.push_back(chapter.uid);
        out.chapter_titles.push_back(chapter.title);
        out.chapter_word_counts.push_back(chapter.word_count);
        out.chapter_indices.push_back(chapter.chapter_index == UINT32_MAX
                                          ? static_cast<uint32_t>(out.chapter_indices.size())
                                          : chapter.chapter_index);
    }
    SaveChapterContext(book_id, chapters);
    return LoadProgressTokens(book_id, out, error);
}

/**
 * 将阅读位置快照上传到微信读书 Web 阅读接口。chapter_index 用于选择已保存目录中的
 * 远端章节；chapter_offset 是当前可获得的本地估算偏移；reading_seconds 是上次成功
 * 上报后的有效阅读秒数。此函数同步签名并发送 HTTP 请求，只能在 worker 中调用。
 */
bool WeReadService::ReportProgress(const std::string& book_id, ProgressContext& context,
                                  int chapter_index, uint32_t chapter_offset, int progress_percent,
                                  uint32_t reading_seconds, const std::string& summary, Error& error) {
    error = Error::kNone;
    if (!SafeBookId(book_id) || context.chapter_uids.empty()) {
        error = last_error_ = Error::kProtocol;
        ESP_LOGW("WeRead", "read report rejected: progress context incomplete");
        return false;
    }
    // 章节元数据可以来自缓存；上报所需的 psvts/token 只在真正上传时补取。
    if (context.psvts.empty() || context.token.empty()) {
        if (!LoadProgressTokens(book_id, context, error)) return false;
    }
    auto build_body = [&](const ProgressContext& ctx, int& out_index) -> std::string {
        if (ctx.chapter_uids.empty() || ctx.psvts.empty() || ctx.token.empty()) return {};
        out_index = std::clamp(chapter_index, 0, static_cast<int>(ctx.chapter_uids.size()) - 1);
        const auto source_chapter_index = static_cast<size_t>(out_index) < ctx.chapter_indices.size()
                                              ? ctx.chapter_indices[out_index]
                                              : static_cast<uint32_t>(out_index);
        const auto now = static_cast<uint64_t>(time(nullptr));
        const auto ts = now * 1000;
        const auto rn = esp_random() % 1000;
        // 微信读书使用时间戳、随机数和阅读器令牌计算 sg；再按字段名排序、URL 编码，
        // 计算 s 签名。
        char digest[65]{};
        const auto sg_input = std::to_string(ts) + std::to_string(rn) + ctx.token;
        uint8_t hash[32];
        const auto* sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
        if (!sha256 || mbedtls_md(sha256, reinterpret_cast<const unsigned char*>(sg_input.data()),
                                  sg_input.size(), hash) != 0) {
            return {};
        }
        for (size_t i = 0; i < sizeof(hash); ++i) std::snprintf(digest + i * 2, 3, "%02x", hash[i]);
        const auto bid = ReaderId(book_id), cid = ReaderId(ctx.chapter_uids[out_index]);
        const auto app_id = WebAppId();
        const auto pc = ctx.pclts.empty() || ctx.pclts == "0" ? ReaderId(std::to_string(now)) : ctx.pclts;
        const int pr = std::clamp(progress_percent, 0, 100);
        const auto seconds = std::min<uint32_t>(reading_seconds, 86400);
        ESP_LOGI("WeRead", "progress upload request book=%s chapter=%u chapter_uid=%s progress=%d offset=%u rt=%u",
                 book_id.c_str(), static_cast<unsigned>(source_chapter_index),
                 ctx.chapter_uids[out_index].c_str(), pr, static_cast<unsigned>(chapter_offset),
                 static_cast<unsigned>(seconds));
        const auto query = "appId=" + UrlEncode(app_id) + "&b=" + UrlEncode(bid) + "&c=" + UrlEncode(cid) +
            "&ci=" + std::to_string(source_chapter_index) + "&co=" + std::to_string(chapter_offset) +
            "&ct=" + std::to_string(now) + "&pc=" + UrlEncode(pc) + "&pr=" + std::to_string(pr) +
            "&ps=" + UrlEncode(ctx.psvts) + "&rn=" + std::to_string(rn) +
            "&rt=" + std::to_string(seconds) + "&sg=" + digest + "&sm=" + UrlEncode(summary) +
            "&ts=" + std::to_string(ts);
        uint32_t a = 0x15051505, b = a;
        for (size_t i = query.size(); i > 1; i -= 2) {
            a ^= uint32_t(static_cast<unsigned char>(query[i - 1])) << ((query.size() - i + 1) % 30);
            b ^= uint32_t(static_cast<unsigned char>(query[i - 2])) << ((i - 1) % 30);
        }
        char signature[16];
        std::snprintf(signature, sizeof(signature), "%lx",
                      static_cast<unsigned long>((a & 0x7fffffff) + (b & 0x7fffffff)));
        // JSON 字段必须与上面的规范签名字符串一致。修改签名字段时，两处都要同步调整。
        return "{\"appId\":\"" + app_id + "\",\"b\":\"" + bid + "\",\"c\":\"" + cid +
            "\",\"ci\":" + std::to_string(source_chapter_index) + ",\"co\":" + std::to_string(chapter_offset) +
            ",\"ct\":" + std::to_string(now) + ",\"pc\":\"" + JsonEscape(pc) + "\",\"pr\":" +
            std::to_string(pr) + ",\"ps\":\"" + JsonEscape(ctx.psvts) + "\",\"rn\":" + std::to_string(rn) +
            ",\"rt\":" + std::to_string(seconds) + ",\"sg\":\"" + digest + "\",\"sm\":\"" +
            JsonEscape(summary) + "\",\"ts\":" + std::to_string(ts) + ",\"s\":\"" + signature + "\"}";
    };
    int source_chapter_index = 0;
    std::string body = build_body(context, source_chapter_index);
    if (body.empty()) {
        error = last_error_ = Error::kUnavailable;
        ESP_LOGW("WeRead", "read report rejected: request build failed book=%s", book_id.c_str());
        return false;
    }
    std::string response;
    int status = 0;
    if (!Request("POST", "/web/book/read", body, response, status)) {
        error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
        ESP_LOGW("WeRead", "read report request failed status=%d error=%d", status, static_cast<int>(error));
        return false;
    }
    Json root(cJSON_ParseWithLength(response.c_str(), response.size()), cJSON_Delete);
    // 读进度请求和拉书架/进度一样，可能在 HTTP 200 下返回会话过期码。
    // 用 refresh token 续期后重发一次，避免把可恢复的登录过期当作普通协议错误。
    if (status == 401 || (root && ApiErrorCode(root.get()) == -2012)) {
        ESP_LOGW("WeRead", "read report session expired; attempting renewal book=%s", book_id.c_str());
        root.reset();
        if (!RenewSession()) {
            ClearSession();
            error = last_error_ = Error::kSessionExpired;
            ESP_LOGW("WeRead", "read report renewal failed book=%s", book_id.c_str());
            return false;
        }
        // 续期只更新登录 cookie；进度上报仍需当前阅读页的 psvts/token/pclts。
        // 重新加载进度上下文，绝不能拿旧 body 原样重发。
        ProgressContext refreshed;
        if (!LoadProgressContext(book_id, refreshed, error)) {
            if (error == Error::kNone) error = last_error_ = Error::kSessionExpired;
            ESP_LOGW("WeRead", "read report context refresh failed book=%s error=%d", book_id.c_str(),
                     static_cast<int>(error));
            return false;
        }
        context = std::move(refreshed);
        body = build_body(context, source_chapter_index);
        if (body.empty()) {
            error = last_error_ = Error::kUnavailable;
            ESP_LOGW("WeRead", "read report request rebuild failed book=%s", book_id.c_str());
            return false;
        }
        response.clear();
        status = 0;
        if (!Request("POST", "/web/book/read", body, response, status)) {
            error = last_error_ == Error::kNone ? Error::kNetwork : last_error_;
            ESP_LOGW("WeRead", "read report retry request failed status=%d error=%d",
                     status, static_cast<int>(error));
            return false;
        }
        root.reset(cJSON_ParseWithLength(response.c_str(), response.size()));
    }
    if (status != 200 || !root || !cJSON_IsObject(root.get()) || ApiErrorCode(root.get()) != 0) {
        const int api_error = root ? ApiErrorCode(root.get()) : 0;
        const bool expired = status == 401 || api_error == -2012;
        if (expired) ClearSession();
        error = last_error_ = expired
                                 ? Error::kSessionExpired : Error::kProtocol;
        ESP_LOGW("WeRead", "read report rejected: unexpected response book=%s bytes=%u api_error=%d",
                 book_id.c_str(), static_cast<unsigned>(response.size()), api_error);
        return false;
    }
    ESP_LOGI("WeRead", "read report HTTP response parsed book=%s chapter=%u progress=%d bytes=%u; remote read-back is separate",
             book_id.c_str(), static_cast<unsigned>(source_chapter_index), std::clamp(progress_percent, 0, 100),
             static_cast<unsigned>(response.size()));
    return true;
}

/**
 * 下载微信读书书籍，并将其作为本地 EPUB 原子安装。
 *
 * 获取目录、下载并校验各章节分片。如果服务端没有直接返回完整 EPUB，就将章节文本或
 * HTML 转为 XHTML；随后校验临时归档并替换缓存目标文件。网络和存储操作均为同步阻塞，
 * 必须在 worker 中执行。progress 是可选的粗略进度回调，供阅读器准备页面显示。
 */
Error WeReadService::DownloadBook(const RemoteBook &book, void (*progress)(int, void*), void* progress_user) try {
    std::lock_guard<std::mutex> operation_lock(operation_mutex_);
    if (!SafeBookId(book.book_id)) {
        ESP_LOGW("WeRead", "download rejected: invalid book id");
        return Error::kInvalidBook;
    }
    // 公众号书籍使用 MP_WXS_* ID 和独立的文章列表/正文接口，不能走普通书籍
    // chapterInfos + e_0/e_1/e_3 分片流程。明确返回不支持，避免误报成 EPUB 协议损坏。
    if (book.book_id.starts_with("MP_WXS_")) {
        ESP_LOGW("WeRead", "public-account download requires the MP article flow; unsupported book=%s",
                 book.book_id.c_str());
        return Error::kUnsupportedContent;
    }
    std::unique_lock<std::mutex> lock(download_mutex, std::try_to_lock);
    if (!lock) {
        ESP_LOGW("WeRead", "download rejected: another download is active");
        return Error::kUnavailable;
    }
    SdAccessTransaction access;
    if (!access || !store_.EnsureStore()) return Error::kStorage;
    auto destination = store_.LocalEpubPath(book);
    if (destination.empty()) return Error::kInvalidBook;
    TempFile temp{std::string(SD_PATH_WEREAD_BOOKS) + "/.download-" + book.book_id + ".part"};
    remove(temp.path.c_str());
    int status = 0;
    std::string response;
    // 统一处理多次下载请求中的 HTTP/API 错误。传入 raw 时，将完整 EPUB 响应直接写入
    // 临时文件；其他请求的响应保留在 response 中供后续解析。
    auto fetch = [&](const char *method, const std::string &path, const std::string &body,
                     const char *referer = nullptr, const char *raw = nullptr, bool stream = false) {
        Error request_error = Error::kNetwork;
        for (int attempt = 1; attempt <= 3; ++attempt) {
            response.clear();
            status = 0;
            if (Request(method, path, body, response, status, false, referer, raw, stream)) {
                request_error = Error::kNone;
            } else {
                request_error = last_error_;
            }
            if (request_error == Error::kNone && response.size() < 4096 && response.starts_with("{")) {
                Json api_response(cJSON_Parse(response.c_str()), cJSON_Delete);
                if (ApiErrorCode(api_response.get()) == -2012) request_error = Error::kSessionExpired;
            }
            if (request_error == Error::kNone && (status == 429 || status >= 500))
                request_error = Error::kNetwork;
            if (request_error == Error::kSessionExpired || status == 401) {
                ESP_LOGW("WeRead", "download session expired path=%s attempt=%d; renewing", path.c_str(), attempt);
                if (attempt < 3 && RenewSession()) continue;
                ClearSession();
                return Error::kSessionExpired;
            }
            if (request_error == Error::kNetwork && attempt < 3) {
                ESP_LOGW("WeRead", "download request retry path=%s attempt=%d", path.c_str(), attempt);
                vTaskDelay(pdMS_TO_TICKS(250 * attempt));
                continue;
            }
            break;
        }
        if (request_error != Error::kNone) return request_error;
        if (status == 401) return Error::kSessionExpired;
        if (status == 403) {
            ESP_LOGW("WeRead", "download request forbidden path=%s", path.c_str());
            return Error::kUnavailable;
        }
        if (status != 200) {
            ESP_LOGW("WeRead", "download request failed path=%s status=%d", path.c_str(), status);
            return Error::kNetwork;
        }
        if (response.size() < 4096 && response.starts_with("{")) {
            Json json(cJSON_Parse(response.c_str()), cJSON_Delete);
            const int api_error = ApiErrorCode(json.get());
            if (api_error) {
                ESP_LOGW("WeRead", "download API error path=%s code=%d", path.c_str(), api_error);
                if (api_error == -2012) ClearSession();
                return api_error == -2012 ? Error::kSessionExpired : Error::kUnavailable;
            }
        }
        return Error::kNone;
    };
    ESP_LOGI("WeRead", "download started");
    if (progress) progress(0, progress_user);
    // chapterInfos 同时决定生成的 EPUB spine 顺序，以及每个本地章节对应的远端 chapterUid。
    auto error = fetch("POST", "/web/book/chapterInfos", "{\"bookIds\":[\"" + book.book_id + "\"]}");
    if (error != Error::kNone) {
        ESP_LOGW("WeRead", "chapter list request failed error=%d", static_cast<int>(error));
        return error;
    }
    std::vector<Chapter> chapters;
    int toc_error = 0;
    if (!ParseTocJson(response, chapters, &toc_error) || chapters.empty()) {
        if (toc_error == -2012) {
            ClearSession();
            return Error::kSessionExpired;
        }
        ESP_LOGW("WeRead", "chapter list parse failed bytes=%u api_error=%d",
                 static_cast<unsigned>(response.size()), toc_error);
        return Error::kProtocol;
    }

    ESP_LOGI("WeRead", "download TOC chapters=%u", static_cast<unsigned>(chapters.size()));
    SaveChapterContext(book.book_id, chapters);
    // 目录响应可能达上百 KB；解析完成后立即释放，避免占用后续逐章下载所需内存。
    response.clear();
    response.shrink_to_fit();
    const auto bid = ReaderId(book.book_id);
    std::string token, manifest, spine, nav;
    std::unordered_map<std::string, std::string> image_entries;
    Archive archive;
    bool archive_ready = false;
    bool whole = false;
    bool cover_added = false;
    // 续传目录由书籍 ID、章节数和目录内容共同决定；目录变化时自动换用新目录。
    const std::string resume_dir = std::string(SD_PATH_WEREAD_BOOKS) + "/.resume-" + book.book_id + "-" +
                                   ResumeSignature(book.book_id, chapters);
    if (!SdEnsureDir(resume_dir.c_str())) return Error::kStorage;
    const std::string cover_referer =
        "https://weread.qq.com/web/reader/" + bid + "k" + ReaderId(chapters.front().uid);

    auto ensure_archive = [&]() -> bool {
        if (archive_ready) return true;
        if (!archive.Begin(temp.path.c_str()) || !archive.Add("mimetype", "application/epub+zip") ||
            !archive.Add(
                "META-INF/container.xml",
                R"(<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)"))
            return false;
        // 封面是可选资源。失败时继续下载正文，避免单个 CDN 图片故障阻断整本书。
        if (!book.cover_url.empty()) {
            TempFile cover_temp{std::string(SD_PATH_WEREAD_BOOKS) + "/.cover-" + book.book_id + ".part"};
            remove(cover_temp.path.c_str());
            std::string cover_url = book.cover_url;
            if (cover_url.starts_with("//")) cover_url = "https:" + cover_url;
            else if (cover_url.front() == '/') cover_url = "https://res.weread.qq.com" + cover_url;
            bool cover_ok = false;
            for (int attempt = 1; attempt <= 3 && !cover_ok; ++attempt) {
                cover_ok = DownloadImage(cover_url, cover_referer.c_str(), cover_temp.path.c_str());
                if (!cover_ok && last_error_ == Error::kSessionExpired && attempt < 3) {
                    if (!RenewSession()) break;
                } else if (!cover_ok && last_error_ == Error::kNetwork && attempt < 3) {
                    vTaskDelay(pdMS_TO_TICKS(250 * attempt));
                } else if (!cover_ok) break;
            }
            if (cover_ok) {
                ImageFormat cover_format{};
                if (DetectImageFormat(cover_temp.path.c_str(), cover_format)) {
                    const std::string cover_href = std::string("images/cover.") + cover_format.extension;
                    if (!archive.AddFile(cover_href, cover_temp.path.c_str())) return false;
                    manifest += "<item id=\"cover-image\" href=\"" + cover_href + "\" media-type=\"" +
                                cover_format.media_type + "\" properties=\"cover-image\"/>";
                    cover_added = true;
                    ESP_LOGI("WeRead", "book cover added format=%s", cover_format.extension);
                } else {
                    ESP_LOGW("WeRead", "book cover ignored: unsupported image format");
                }
            } else {
                ESP_LOGW("WeRead", "book cover unavailable error=%d; continue without cover",
                         static_cast<int>(last_error_));
            }
        }
        archive_ready = true;
        return true;
    };

    auto append_cached_chapter = [&](size_t index, const std::vector<CachedImage>& images) -> bool {
        const auto id = "c" + std::to_string(index + 1);
        if (!archive.AddFile(id + ".xhtml", CachedChapterXhtmlPath(resume_dir, index).c_str())) return false;
        for (size_t image_index = 0; image_index < images.size(); ++image_index) {
            const auto& image = images[image_index];
            if (!archive.AddFile(image.href, (resume_dir + "/" + image.filename).c_str())) return false;
            manifest += "<item id=\"" + id + "-img" + std::to_string(image_index + 1) + "\" href=\"" + image.href +
                        "\" media-type=\"" + image.media_type + "\"/>";
        }
        auto title = Xml(chapters[index].title);
        manifest += "<item id=\"" + id + "\" href=\"" + id + ".xhtml\" media-type=\"application/xhtml+xml\"/>";
        spine += "<itemref idref=\"" + id + "\"/>";
        nav += "<li><a href=\"" + id + ".xhtml\">" + title + "</a></li>";
        return true;
    };

    const auto report_chapter_progress = [&](size_t index) {
        if (progress)
            progress(static_cast<int>((index + 1) * kChapterTransferProgressEndPercent / chapters.size()),
                     progress_user);
    };

    size_t retry_chapter = SIZE_MAX;
    unsigned empty_object_retries = 0;
    for (size_t i = 0; i < chapters.size(); ++i) {
        if (SdAccessIsQuiescing()) return Error::kCancelled;
        if (retry_chapter != i) {
            retry_chapter = SIZE_MAX;
            empty_object_retries = 0;
        }

        // 优先复用上一轮已经完成并落盘的章节，只重新打包 EPUB。
        std::vector<CachedImage> cached_images;
        if (LoadCachedChapter(resume_dir, i, cached_images)) {
            if (!ensure_archive() || !append_cached_chapter(i, cached_images)) return Error::kStorage;
            ESP_LOGI("WeRead", "resume cached chapter %u/%u images=%u", static_cast<unsigned>(i + 1),
                     static_cast<unsigned>(chapters.size()), static_cast<unsigned>(cached_images.size()));
            report_chapter_progress(i);
            continue;
        }

        const auto cid = ReaderId(chapters[i].uid);
        const auto path = "/web/reader/" + bid + "k" + cid;
        const auto referer = "https://weread.qq.com" + path;
        if (token.empty()) {
            error = fetch("GET", path, {}, referer.c_str());
            if (error != Error::kNone) return error;
            auto key = response.find("\"psvts\"");
            if (key == response.npos) {
                ESP_LOGW("WeRead", "reader page missing psvts token bytes=%u content_type=response",
                         static_cast<unsigned>(response.size()));
                return Error::kUnavailable;
            }
            auto colon = response.find(':', key + 7);
            auto start = response.find('"', colon);
            if (start == response.npos) return Error::kProtocol;
            auto end = response.find('"', start + 1);
            if (end == response.npos || end - start > 128) return Error::kProtocol;
            token = response.substr(start + 1, end - start - 1);
            if (token.empty() ||
                token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~") !=
                    token.npos)
                return Error::kProtocol;
        }
        auto shard = [&](const char *suffix, const char *raw = nullptr, bool stream = false) {
            auto body = ContentRequest(bid, cid, token);
            if (body.empty()) return Error::kProtocol;
            return fetch("POST", std::string("/web/book/chapter/") + suffix, body, referer.c_str(), raw, stream);
        };
        // 第一个响应为空时，可能表示微信读书已将完整 EPUB 直接写入 raw 指定的路径；
        // 否则响应内容是编码后的章节分片。
        const auto shard_base = std::string(SD_PATH_WEREAD_BOOKS) + "/.chapter-" + book.book_id + "-" +
                                std::to_string(i + 1);
        TempFile e0_file{shard_base + "-e0.part"};
        remove(e0_file.path.c_str());
        error = shard("e_0", e0_file.path.c_str(), true);
        if (error != Error::kNone) {
            if (status == 403) {
                token.clear();
                if (++empty_object_retries >= 3) return Error::kUnavailable;
                retry_chapter = i;
                vTaskDelay(pdMS_TO_TICKS(300 * empty_object_retries));
                --i;
                continue;
            }
            return error;
        }
        ESP_LOGI("WeRead", "chapter shard response chapter=%u part=e_0 status=%d body_bytes=%u file_bytes=%u",
                 static_cast<unsigned>(i + 1), status, static_cast<unsigned>(response.size()),
                 static_cast<unsigned>(FileSize(e0_file.path.c_str())));
        // 流式响应不经过 response 字符串；必须检查落盘文件，HTTP 200 的 "{}" 表示 token 已失效。
        if (FileIsEmptyJsonObject(e0_file.path.c_str())) {
            ESP_LOGW("WeRead", "chapter shard empty object chapter=%u part=e_0; refreshing psvts",
                     static_cast<unsigned>(i + 1));
            token.clear();
            if (++empty_object_retries >= 3) return Error::kUnavailable;
            retry_chapter = i;
            vTaskDelay(pdMS_TO_TICKS(300 * empty_object_retries));
            --i;
            continue;
        }
        const int file_api_error = FileApiErrorCode(e0_file.path.c_str());
        if (file_api_error == -2012) {
            ClearSession();
            return Error::kSessionExpired;
        }
        if (file_api_error) {
            ESP_LOGW("WeRead", "chapter shard API error chapter=%u part=e_0 code=%d",
                     static_cast<unsigned>(i + 1), file_api_error);
            return Error::kUnavailable;
        }
        if (i == 0 && response.empty() && FileStartsWith(e0_file.path.c_str(), "PK\003\004")) {
            if (!CopyFile(e0_file.path.c_str(), temp.path.c_str())) return Error::kStorage;
            whole = true;
            break;
        }
        bool plain = false;
        if (response.starts_with("{")) {
            Json json(cJSON_Parse(response.c_str()), cJSON_Delete);
            if (!cJSON_GetObjectItemCaseSensitive(json.get(), "bookId")) {
                ESP_LOGW("WeRead", "chapter shard returned unexpected JSON bytes=%u",
                         static_cast<unsigned>(response.size()));
                return Error::kUnavailable;
            }
            plain = true;
        }
        std::string content;
        TempFile decoded{shard_base + ".decoded.part"};
        if (plain) {
            // 纯文本接口使用小型 JSON 分片响应；校验后再解码。
            for (const auto* part : {"t_0", "t_1"}) {
                vTaskDelay(pdMS_TO_TICKS(150));
                error = shard(part);
                if (error != Error::kNone) return error;
                if (response.size() <= 32 ||
                    strncasecmp(response.c_str(), Digest(std::string_view(response).substr(32)).c_str(), 32) != 0)
                    return Error::kProtocol;
                content.append(response, 32);
            }
            if (!Decode(content)) return Error::kProtocol;
            std::unique_ptr<FILE, decltype(&fclose)> decoded_file(fopen(decoded.path.c_str(), "wb"), fclose);
            if (!decoded_file || fwrite(content.data(), 1, content.size(), decoded_file.get()) != content.size() ||
                fflush(decoded_file.get()) != 0) return Error::kStorage;
        } else {
            std::vector<std::string> shard_paths{e0_file.path};
            std::array<TempFile, 2> shard_files;
            size_t shard_index = 0;
            bool retry_after_empty = false;
            for (const auto* part : {"e_1", "e_3"}) {
                vTaskDelay(pdMS_TO_TICKS(150));
                auto& shard_file = shard_files[shard_index++];
                shard_file.path = shard_base + (part[2] == '1' ? "-e1.part" : "-e3.part");
                remove(shard_file.path.c_str());
                error = shard(part, shard_file.path.c_str(), true);
                if (error != Error::kNone) {
                    if (status == 403) {
                        retry_after_empty = true;
                        break;
                    }
                    return error;
                }
                ESP_LOGI("WeRead", "chapter shard response chapter=%u part=%s status=%d body_bytes=%u file_bytes=%u",
                         static_cast<unsigned>(i + 1), part, status, static_cast<unsigned>(response.size()),
                         static_cast<unsigned>(FileSize(shard_file.path.c_str())));
                if (!response.empty()) return Error::kProtocol;
                const int shard_api_error = FileApiErrorCode(shard_file.path.c_str());
                if (shard_api_error == -2012) {
                    ClearSession();
                    return Error::kSessionExpired;
                }
                if (shard_api_error) {
                    ESP_LOGW("WeRead", "chapter shard API error chapter=%u part=%s code=%d",
                             static_cast<unsigned>(i + 1), part, shard_api_error);
                    return Error::kUnavailable;
                }
                if (FileIsEmptyJsonObject(shard_file.path.c_str())) {
                    ESP_LOGW("WeRead", "chapter shard empty object chapter=%u part=%s; refreshing psvts",
                             static_cast<unsigned>(i + 1), part);
                    retry_after_empty = true;
                    break;
                }
                shard_paths.push_back(shard_file.path);
            }
            if (retry_after_empty) {
                token.clear();
                if (++empty_object_retries >= 3) return Error::kUnavailable;
                retry_chapter = i;
                vTaskDelay(pdMS_TO_TICKS(300 * empty_object_retries));
                --i;
                continue;
            }
            TempFile encoded{shard_base + ".encoded.part"};
            if (!DecodeShardFiles(shard_paths, encoded.path.c_str(), decoded.path.c_str())) {
                ESP_LOGW("WeRead", "chapter shard validation/decode failed chapter=%u shard_count=%u",
                         static_cast<unsigned>(i + 1), static_cast<unsigned>(shard_paths.size()));
                return Error::kProtocol;
            }
        }
        // 某些书籍解码第一个响应后，得到的就是完整 EPUB。
        if (i == 0 && FileStartsWith(decoded.path.c_str(), "PK\003\004")) {
            if (!CopyFile(decoded.path.c_str(), temp.path.c_str())) return Error::kStorage;
            whole = true;
            break;
        }
        TempFile source_file{std::string(SD_PATH_WEREAD_BOOKS) + "/.chapter-source-" + book.book_id + "-" +
                             std::to_string(i + 1) + ".part"};
        TempFile xhtml_file{std::string(SD_PATH_WEREAD_BOOKS) + "/.chapter-xhtml-" + book.book_id + "-" +
                            std::to_string(i + 1) + ".part"};
        if (plain) {
            std::unique_ptr<FILE, decltype(&fclose)> source(fopen(source_file.path.c_str(), "wb"), fclose);
            if (!source || fwrite(content.data(), 1, content.size(), source.get()) != content.size() ||
                fflush(source.get()) != 0) return Error::kStorage;
        }
        bool converted = false;
        std::vector<CachedImage> chapter_images;
        if (plain) {
            converted = PlainTextToXhtml(source_file.path.c_str(), xhtml_file.path.c_str(), chapters[i].title);
        } else if (!FileLooksLikeHtml(decoded.path.c_str())) {
            ESP_LOGW("WeRead", "decoded chapter has no HTML markup chapter=%u bytes=%u",
                     static_cast<unsigned>(i + 1), static_cast<unsigned>(FileSize(decoded.path.c_str())));
        } else {
            std::unique_ptr<FILE, decltype(&fclose)> source(fopen(decoded.path.c_str(), "rb"), fclose);
            std::unique_ptr<FILE, decltype(&fclose)> output(fopen(xhtml_file.path.c_str(), "wb"), fclose);
            Error image_error = Error::kNone;
            unsigned chapter_image_index = 0;
            auto resolve_image = [&](const std::string& raw_url, std::string& local_href) {
                std::string image_url = raw_url;
                if (image_url.starts_with("//")) image_url = "https:" + image_url;
                else if (!image_url.empty() && image_url.front() == '/')
                    image_url = "https://res.weread.qq.com" + image_url;
                if (!image_url.starts_with("https://")) return false;
                auto existing = image_entries.find(image_url);
                if (existing != image_entries.end()) { local_href = existing->second; return true; }
                const unsigned image_index = ++chapter_image_index;
                TempFile image_temp{std::string(SD_PATH_WEREAD_BOOKS) + "/.image-" + book.book_id + "-" +
                                    std::to_string(i + 1) + "-" + std::to_string(image_index) + ".part"};
                remove(image_temp.path.c_str());
                bool image_ok = false;
                for (int attempt = 1; attempt <= 3 && !image_ok; ++attempt) {
                    image_ok = DownloadImage(image_url, referer.c_str(), image_temp.path.c_str());
                    if (!image_ok && last_error_ == Error::kSessionExpired && attempt < 3) {
                        if (!RenewSession()) break;
                    } else if (!image_ok && last_error_ == Error::kNetwork && attempt < 3) {
                        vTaskDelay(pdMS_TO_TICKS(250 * attempt));
                    } else if (!image_ok) break;
                }
                if (!image_ok) {
                    image_error = last_error_;
                    if (last_error_ == Error::kSessionExpired) ClearSession();
                    ESP_LOGW("WeRead", "chapter image omitted chapter=%u image=%u error=%d",
                             static_cast<unsigned>(i + 1), image_index, static_cast<int>(last_error_));
                    return false;
                }
                ImageFormat format{};
                if (!DetectImageFormat(image_temp.path.c_str(), format)) {
                    ESP_LOGW("WeRead", "chapter image omitted: unsupported format chapter=%u image=%u",
                             static_cast<unsigned>(i + 1), image_index);
                    return false;
                }
                const std::string filename = "c" + std::to_string(i + 1) + "-img" +
                                             std::to_string(image_index) + "." + format.extension;
                const std::string href = "images/" + filename;
                if (!CopyFile(image_temp.path.c_str(), (resume_dir + "/" + filename).c_str())) {
                    image_error = Error::kStorage;
                    return false;
                }
                local_href = href;
                image_entries.emplace(image_url, href);
                chapter_images.push_back({href, format.media_type, filename});
                return true;
            };
            if (source && output) {
                ChapterXhtmlSanitizer sanitizer(source.get(), output.get(), chapters[i].title, resolve_image);
                converted = sanitizer.Convert();
            }
            if (image_error == Error::kStorage) return Error::kStorage;
        }
        if (!converted) {
            ESP_LOGW("WeRead", "chapter conversion failed chapter=%u paid=%d bytes=%u",
                     static_cast<unsigned>(i + 1), chapters[i].paid ? 1 : 0,
                     static_cast<unsigned>(plain ? content.size() : FileSize(decoded.path.c_str())));
            return Error::kUnavailable;
        }
        // 先落盘续传缓存，再写入本次 ZIP；进程中断后下次可从这里继续。
        if (!SaveCachedChapter(resume_dir, i, xhtml_file.path, chapter_images)) return Error::kStorage;
        if (!ensure_archive() || !append_cached_chapter(i, chapter_images)) return Error::kStorage;
        ESP_LOGI("WeRead", "download chapter %u/%u images=%u", (unsigned)i + 1, (unsigned)chapters.size(),
                 static_cast<unsigned>(chapter_images.size()));
        report_chapter_progress(i);
    }
    if (!whole) {
        // 所有章节文档写完后，再补齐 EPUB 包元数据。
        auto opf = "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" "
                   "prefix=\"dcterms: http://purl.org/dc/terms/\" "
                   "unique-identifier=\"uid\"><metadata "
                   "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:identifier id=\"uid\">" +
                   book.book_id + "</dc:identifier><dc:title>" + Xml(book.title) + "</dc:title><dc:creator>" +
                   Xml(book.author) + "</dc:creator><dc:language>zh</dc:language>" +
                   "<meta property=\"dcterms:modified\">" + [&] { char timestamp[32];
                       std::time_t now = std::time(nullptr); std::tm utc{}; gmtime_r(&now, &utc);
                       std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
                       return std::string(timestamp); }() + "</meta>" +
                   (cover_added ? "<meta name=\"cover\" content=\"cover-image\"/>" : "") +
                   "</metadata><manifest>" +
                   manifest +
                   "<item id=\"styles\" href=\"styles.css\" media-type=\"text/css\"/>" +
                   "<item id=\"nav\" properties=\"nav\" href=\"nav.xhtml\" "
                   "media-type=\"application/xhtml+xml\"/></manifest><spine>" +
                   spine + "</spine></package>";
        if (!archive.Add("book.opf", opf) ||
            !archive.Add("styles.css", "body { line-height: 1.7; } p { text-indent: 2em; margin: 0 0 0.8em; } "
                                       "img { max-width: 100%; height: auto; }") ||
            !archive.Add("nav.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\" "
                                      "xmlns:epub=\"http://www.idpf.org/2007/ops\"><head><title>目录</title></"
                                      "head><body><nav epub:type=\"toc\"><ol>" +
                                          nav + "</ol></nav></body></html>") ||
            !archive.Close())
            return Error::kStorage;
    }
    // 替换已有缓存前先校验完整归档，避免损坏的新文件覆盖可用副本。
    EpubDocument epub;
    if (!epub.Open(temp.path.c_str(), false) || epub.SpineCount() == 0) return Error::kProtocol;
    epub.Close();
    if (!store_.AtomicReplace(temp.path, destination)) return Error::kStorage;
    RemoveResumeCache(resume_dir, chapters.size());
    InvalidateBookLibraryCache();
    ESP_LOGI("WeRead", "download committed to local shelf");
    if (progress) progress(100, progress_user);
    return Error::kNone;
} catch (const std::bad_alloc &) {
    ESP_LOGW("WeRead", "not enough memory to download chapter");
    return Error::kUnavailable;
}

Error WeReadService::DownloadArticle(const std::string& account_id, const RemoteArticle& article,
                                     void (*progress)(int, const char*, void*), void* progress_user) try {
    std::lock_guard<std::mutex> operation_lock(operation_mutex_);
    if (!SafeBookId(account_id) || !account_id.starts_with("MP_WXS_") || article.review_id.empty() ||
        article.review_id.size() >= 192 ||
        !std::all_of(article.review_id.begin(), article.review_id.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '_' || c == '-' || c == '~';
        })) {
        ESP_LOGW("WeRead", "article open rejected: invalid IDs");
        return Error::kInvalidBook;
    }
    const int64_t started_us = esp_timer_get_time();
    ESP_LOGI("WeRead", "article open start account=%s review=%s", account_id.c_str(), article.review_id.c_str());
    // HTML 直接流式落盘，但 TLS、接收队列与图片处理仍需工作内存。
    FirmwareMemoryDemand memory_demand(kFirmwarePsramReserveBytes);
    std::unique_lock<std::mutex> lock(download_mutex, std::try_to_lock);
    if (!lock) {
        ESP_LOGW("WeRead", "article open rejected: another download is active review=%s", article.review_id.c_str());
        return Error::kBusy;
    }

    WeReadStore store;
    const std::string destination = store.ArticleEpubPath(account_id, article.review_id);
    if (destination.empty()) {
        ESP_LOGW("WeRead", "article open rejected: cache path invalid review=%s", article.review_id.c_str());
        return Error::kInvalidBook;
    }
    const std::string account_dir = std::string(SD_PATH_WEREAD_BOOKS) + "/Articles/" + account_id;
    const std::string articles_dir = std::string(SD_PATH_WEREAD_BOOKS) + "/Articles";
    SdAccessTransaction access;
    if (!access || !store.EnsureStore() || !SdEnsureDir(articles_dir.c_str()) ||
        !SdEnsureDir(account_dir.c_str())) {
        ESP_LOGE("WeRead", "article cache directory setup failed account=%s", account_id.c_str());
        return Error::kStorage;
    }

    auto valid_epub = [](const char* path) {
        SdAccessTransaction transaction;
        if (!transaction) return false;
        struct stat st{};
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
        EpubDocument epub;
        return epub.Open(path, false) && epub.SpineCount() > 0;
    };
    if (valid_epub(destination.c_str())) {
        ESP_LOGI("WeRead", "article cache hit review=%s bytes=%u", article.review_id.c_str(),
                 static_cast<unsigned>(FileSize(destination.c_str())));
        if (progress) progress(100, "正在打开本地文章缓存", progress_user);
        return Error::kNone;
    }
    ESP_LOGI("WeRead", "article cache miss or invalid review=%s", article.review_id.c_str());

    TempFile html_temp{destination + ".html.part"};
    TempFile xhtml_temp{destination + ".xhtml.part"};
    TempFile epub_temp{destination + ".part"};
    remove(html_temp.path.c_str());
    remove(xhtml_temp.path.c_str());
    remove(epub_temp.path.c_str());
    auto report = [&](int pct, const char* status) { if (progress) progress(pct, status, progress_user); };
    report(3, "正在获取文章正文");

    const std::string content_path = "/web/mp/content?reviewId=" + UrlEncode(article.review_id);
    std::string response;
    int status = 0;
    bool fetched = Request("GET", content_path, {}, response, status, false, nullptr,
                           html_temp.path.c_str(), true);
    ESP_LOGI("WeRead", "article content response review=%s transport=%d status=%d bytes=%u error=%d",
             article.review_id.c_str(), fetched ? 1 : 0, status,
             static_cast<unsigned>(FileSize(html_temp.path.c_str())), static_cast<int>(last_error_));
    auto api_error = [&]() {
        if (response.empty() || response.size() >= 4096 || response.front() != '{') return 0;
        Json json(cJSON_Parse(response.c_str()), cJSON_Delete);
        return ApiErrorCode(json.get());
    };
    if (fetched && (status == 401 || api_error() == -2012)) {
        ESP_LOGW("WeRead", "article content session renewal requested review=%s status=%d",
                 article.review_id.c_str(), status);
        response.clear();
        remove(html_temp.path.c_str());
        if (!RenewSession()) {
            ClearSession();
            ESP_LOGE("WeRead", "article content session renewal failed review=%s", article.review_id.c_str());
            return Error::kSessionExpired;
        }
        fetched = Request("GET", content_path, {}, response, status, false, nullptr,
                          html_temp.path.c_str(), true);
        ESP_LOGI("WeRead", "article content retry review=%s transport=%d status=%d bytes=%u error=%d",
                 article.review_id.c_str(), fetched ? 1 : 0, status,
                 static_cast<unsigned>(FileSize(html_temp.path.c_str())), static_cast<int>(last_error_));
    }
    if (!fetched || status != 200) {
        if (status == 401 || api_error() == -2012) {
            ClearSession();
            ESP_LOGE("WeRead", "article content session expired review=%s status=%d", article.review_id.c_str(), status);
            return Error::kSessionExpired;
        }
        ESP_LOGE("WeRead", "article content request failed review=%s status=%d error=%d",
                 article.review_id.c_str(), status, static_cast<int>(last_error_));
        return last_error_ == Error::kNone ? Error::kNetwork : last_error_;
    }
    if (api_error() != 0) {
        if (api_error() == -2012) {
            ClearSession();
            ESP_LOGE("WeRead", "article content session expired review=%s", article.review_id.c_str());
            return Error::kSessionExpired;
        }
        ESP_LOGW("WeRead", "article content API rejected request review=%s api_error=%d",
                 article.review_id.c_str(), api_error());
        return Error::kApiRejected;
    }
    ESP_LOGI("WeRead", "article HTML received review=%s bytes=%u", article.review_id.c_str(),
             static_cast<unsigned>(FileSize(html_temp.path.c_str())));
    report(18, "正在整理文章和图片");

    std::string manifest = "<item id=\"article\" href=\"article.xhtml\" media-type=\"application/xhtml+xml\"/>";
    struct ArticleImage {
        TempFile file;
        std::string href;
        std::string media_type;
    };
    std::vector<ArticleImage> images;
    std::unordered_map<std::string, std::string> image_cache;
    size_t image_seen = 0;
    size_t image_failed = 0;
    const std::string referer = "https://weread.qq.com/web/mp/reader/" + UrlEncode(account_id);
    std::unique_ptr<FILE, decltype(&fclose)> html(fopen(html_temp.path.c_str(), "rb"), fclose);
    std::unique_ptr<FILE, decltype(&fclose)> xhtml(fopen(xhtml_temp.path.c_str(), "wb"), fclose);
    if (!html || !xhtml) {
        ESP_LOGE("WeRead", "article conversion files unavailable review=%s", article.review_id.c_str());
        return Error::kStorage;
    }
    auto resolve_image = [&](const std::string& raw_url, std::string& local_href) {
        const size_t image_index = image_seen++;
        std::string url = raw_url;
        if (url.starts_with("//")) url = "https:" + url;
        if (!url.starts_with("https://")) {
            ++image_failed;
            ESP_LOGW("WeRead", "article image skipped review=%s index=%u reason=invalid_url",
                     article.review_id.c_str(), static_cast<unsigned>(image_index));
            return false;
        }
        if (const auto cached = image_cache.find(url); cached != image_cache.end()) {
            local_href = cached->second;
            return true;
        }
        if (images.size() >= 64) {
            ++image_failed;
            ESP_LOGW("WeRead", "article image skipped review=%s index=%u reason=image_limit",
                     article.review_id.c_str(), static_cast<unsigned>(image_index));
            return false;
        }
        const std::string temp_path = destination + ".img-" + std::to_string(image_index) + ".part";
        TempFile image_temp{temp_path};
        bool downloaded = false;
        for (int attempt = 1; attempt <= 2 && !downloaded; ++attempt) {
            downloaded = DownloadImage(url, referer.c_str(), image_temp.path.c_str());
            if (!downloaded && last_error_ == Error::kNetwork && attempt < 2)
                vTaskDelay(pdMS_TO_TICKS(200));
        }
        ImageFormat format{};
        const bool format_valid = downloaded && DetectImageFormat(image_temp.path.c_str(), format);
        if (!downloaded || !format_valid) {
            ++image_failed;
            ESP_LOGW("WeRead", "article image skipped review=%s index=%u reason=%s error=%d",
                     article.review_id.c_str(), static_cast<unsigned>(image_index),
                     downloaded ? "invalid_format" : "download_failed", static_cast<int>(last_error_));
            return false;
        }
        local_href = "images/article-" + std::to_string(images.size()) + "." + format.extension;
        image_cache.emplace(url, local_href);
        images.push_back({std::move(image_temp), local_href, format.media_type});
        ESP_LOGD("WeRead", "article image saved review=%s index=%u format=%s",
                 article.review_id.c_str(), static_cast<unsigned>(image_index), format.extension);
        return true;
    };
    ChapterXhtmlSanitizer sanitizer(html.get(), xhtml.get(), article.title, resolve_image, true);
    const bool converted = sanitizer.Convert();
    xhtml.reset();
    html.reset();
    if (!converted) {
        ESP_LOGE("WeRead", "article HTML conversion failed review=%s reason=%s body_found=%d html_bytes=%u oversized_tags=%u images=%u image_failures=%u",
                 article.review_id.c_str(), sanitizer.FailureReason(), sanitizer.ArticleBodyFound() ? 1 : 0,
                 static_cast<unsigned>(FileSize(html_temp.path.c_str())), sanitizer.OversizedTagCount(),
                 static_cast<unsigned>(images.size()), static_cast<unsigned>(image_failed));
        return Error::kContentInvalid;
    }
    ESP_LOGI("WeRead", "article HTML converted review=%s oversized_tags=%u images_seen=%u images_saved=%u images_skipped=%u",
             article.review_id.c_str(), sanitizer.OversizedTagCount(),
             static_cast<unsigned>(image_seen), static_cast<unsigned>(images.size()),
             static_cast<unsigned>(image_failed));
    for (size_t i = 0; i < images.size(); ++i) {
        manifest += "<item id=\"image" + std::to_string(i) + "\" href=\"" + images[i].href +
                    "\" media-type=\"" + images[i].media_type + "\"/>";
    }

    report(72, "正在生成文章 EPUB");
    Archive archive;
    const auto title_xml = Xml(article.title);
    const std::string container = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
        "<rootfiles><rootfile full-path=\"book.opf\" media-type=\"application/oebps-package+xml\"/>"
        "</rootfiles></container>";
    const std::string opf = "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" "
        "unique-identifier=\"uid\"><metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
        "<dc:identifier id=\"uid\">" + Xml(article.review_id) + "</dc:identifier><dc:title>" +
        title_xml + "</dc:title><dc:creator>微信公众号</dc:creator><dc:language>zh</dc:language>"
        "</metadata><manifest>" + manifest + "<item id=\"nav\" properties=\"nav\" href=\"nav.xhtml\" "
        "media-type=\"application/xhtml+xml\"/><item id=\"style\" href=\"styles.css\" "
        "media-type=\"text/css\"/></manifest><spine><itemref idref=\"article\"/></spine></package>";
    if (!archive.Begin(epub_temp.path.c_str()) || !archive.Add("mimetype", "application/epub+zip") ||
        !archive.Add("META-INF/container.xml", container) || !archive.Add("book.opf", opf) ||
        !archive.Add("styles.css", "body { line-height: 1.7; } img { max-width: 100%; height: auto; }") ||
        !archive.Add("nav.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\" "
                     "xmlns:epub=\"http://www.idpf.org/2007/ops\"><head><title>目录</title></head>"
                     "<body><nav epub:type=\"toc\"><ol><li><a href=\"article.xhtml\">" + title_xml +
                     "</a></li></ol></nav></body></html>") ||
        !archive.AddFile("article.xhtml", xhtml_temp.path.c_str())) {
        ESP_LOGE("WeRead", "article EPUB packaging failed review=%s", article.review_id.c_str());
        return Error::kStorage;
    }
    for (const auto& image : images) {
        if (!archive.AddFile(image.href, image.file.path.c_str())) {
            ESP_LOGE("WeRead", "article EPUB image packaging failed review=%s href=%s",
                     article.review_id.c_str(), image.href.c_str());
            return Error::kStorage;
        }
    }
    if (!archive.Close()) {
        ESP_LOGE("WeRead", "article EPUB archive close failed review=%s", article.review_id.c_str());
        return Error::kStorage;
    }

    report(92, "正在校验文章缓存");
    EpubDocument epub;
    if (!epub.Open(epub_temp.path.c_str(), false) || epub.SpineCount() == 0) {
        ESP_LOGE("WeRead", "article EPUB validation failed review=%s bytes=%u",
                 article.review_id.c_str(), static_cast<unsigned>(FileSize(epub_temp.path.c_str())));
        return Error::kProtocol;
    }
    epub.Close();
    if (!store.AtomicReplace(epub_temp.path, destination)) {
        ESP_LOGE("WeRead", "article EPUB install failed review=%s", article.review_id.c_str());
        return Error::kStorage;
    }
    ESP_LOGI("WeRead", "article open ready review=%s bytes=%u elapsed_ms=%lld images=%u skipped=%u",
             article.review_id.c_str(), static_cast<unsigned>(FileSize(destination.c_str())),
             static_cast<long long>((esp_timer_get_time() - started_us) / 1000),
             static_cast<unsigned>(images.size()), static_cast<unsigned>(image_failed));
    report(100, "文章缓存完成");
    return Error::kNone;
} catch (const std::bad_alloc&) {
    ESP_LOGE("WeRead", "article open failed: out of memory account=%s review=%s",
             account_id.c_str(), article.review_id.c_str());
    return Error::kUnavailable;
}
} // namespace reader::weread
