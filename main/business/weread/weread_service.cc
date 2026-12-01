#include "weread_service.h"

#include "api_http.h"
#include "board.h"
#include "power_policy.h"
#include "download_gate.h"
#include "sd_access.h"
#include "sd_paths.h"

#include <cJSON.h>
#include "src/libs/thorvg/rapidjson/reader.h"
#include <array>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace reader::weread {
std::mutex WeReadService::operation_mutex_;

namespace {
constexpr const char* TAG = "WeRead";
constexpr const char* kHost = "https://weread.qq.com";
constexpr const char* kReferer = "https://weread.qq.com/";
constexpr const char* kAgent = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/135.0 Safari/537.36";
constexpr size_t kMaxJsonBytes = 2 * 1024 * 1024;
constexpr size_t kMaxDownloadResponseBytes = 24 * 1024 * 1024;
constexpr size_t kMaxImageBytes = 8 * 1024 * 1024;
// WeRead can respond slowly on the device's Wi-Fi link. Bound the full request
// while allowing a little more time than the previous 20-second socket timeout.
constexpr int kRequestTimeoutMs = 30000;

struct HttpsUrlParts { std::string host, path; };

/** 只接受标准 HTTPS URL，不接受 userinfo、端口或控制字符。 */
bool ParseHttpsUrl(const std::string& url, HttpsUrlParts& parts) {
    constexpr std::string_view prefix = "https://";
    if (!url.starts_with(prefix)) return false;
    const auto host_start = prefix.size();
    const auto path_start = url.find('/', host_start);
    const auto host_end = path_start == std::string::npos ? url.size() : path_start;
    if (host_end == host_start) return false;
    parts.host = url.substr(host_start, host_end - host_start);
    std::transform(parts.host.begin(), parts.host.end(), parts.host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (parts.host.find_first_of("@:#?\\\\ \t\r\n") != std::string::npos) return false;
    parts.path = path_start == std::string::npos ? "/" : url.substr(path_start);
    return parts.path.find_first_of("\r\n") == std::string::npos;
}

/** 图片 URL 来自章节 HTML；仅放行 WeRead 与腾讯对象存储/CDN 主机。 */
bool AllowedImageHost(const std::string& host) {
    const auto suffix = [&](std::string_view value) {
        return host.size() > value.size() && host.compare(host.size() - value.size(), value.size(), value) == 0;
    };
    return host == "weread.qq.com" || suffix(".weread.qq.com") || host == "mmbiz.qpic.cn" ||
           suffix(".mmbiz.qpic.cn") || suffix(".myqcloud.com") ||
           suffix(".gfp.tencent-cloud.com");
}

bool IsWereadHost(const std::string& host) {
    constexpr std::string_view suffix = ".weread.qq.com";
    return host == "weread.qq.com" ||
           (host.size() > suffix.size() && host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0);
}

std::string ResolveRedirect(const std::string& current_url, const std::string& location) {
    if (location.starts_with("https://")) return location;
    if (location.starts_with("//")) return "https:" + location;
    HttpsUrlParts current;
    if (!ParseHttpsUrl(current_url, current) || location.empty()) return {};
    if (location.front() == '/') return "https://" + current.host + location;
    const auto slash = current.path.rfind('/');
    return "https://" + current.host + current.path.substr(0, slash == std::string::npos ? 0 : slash + 1) + location;
}

/** Read a string field, returning empty when absent or not a string. */
std::string JsonString(const cJSON* object, const char* key) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(value) || value->valuestring == nullptr) return {};
    return value->valuestring;
}

/** Read a string or integer-like JSON number as text (used for WeRead IDs). */
std::string JsonStringOrNumber(const cJSON* object, const char* key) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (cJSON_IsString(value) && value->valuestring != nullptr) return value->valuestring;
    if (!cJSON_IsNumber(value) || value->valuedouble < 0 || value->valuedouble > 9007199254740991.0 ||
        value->valuedouble != static_cast<double>(static_cast<uint64_t>(value->valuedouble))) {
        return {};
    }
    char buffer[24];
    const int length = std::snprintf(buffer, sizeof(buffer), "%.0f", value->valuedouble);
    return length > 0 && static_cast<size_t>(length) < sizeof(buffer) ? std::string(buffer, length) : std::string{};
}

/** Read the WeRead account ID fields used by CrossMux, preferring webLoginVid. */
std::string JsonLoginVid(const cJSON* object) {
    constexpr const char* kFields[] = {"webLoginVid", "vid", "userVid", "user_vid"};
    for (const char* field : kFields) {
        std::string value = JsonStringOrNumber(object, field);
        if (!value.empty()) return value;
    }
    return {};
}

/** Read an unsigned integer encoded as either a JSON number or decimal string. */
uint32_t JsonUint(const cJSON* object, const char* key) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (cJSON_IsNumber(value) && value->valuedouble >= 0 && value->valuedouble <= UINT32_MAX)
        return static_cast<uint32_t>(value->valuedouble);
    if (cJSON_IsString(value) && value->valuestring) {
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(value->valuestring, &end, 10);
        if (end != value->valuestring && *end == '\0' && parsed <= UINT32_MAX) return static_cast<uint32_t>(parsed);
    }
    return 0;
}

uint64_t JsonUint64(const cJSON* object, const char* key) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (cJSON_IsNumber(value) && value->valuedouble >= 0 && value->valuedouble <= 9007199254740991.0)
        return static_cast<uint64_t>(value->valuedouble);
    if (cJSON_IsString(value) && value->valuestring) {
        char* end = nullptr;
        const auto parsed = std::strtoull(value->valuestring, &end, 10);
        if (end != value->valuestring && *end == '\0') return parsed;
    }
    return 0;
}

/** Accept the boolean encodings used by the WeRead responses. */
bool JsonTruthy(const cJSON* value) {
    return cJSON_IsTrue(value) || (cJSON_IsNumber(value) && value->valueint != 0) ||
           (cJSON_IsString(value) && value->valuestring && std::strcmp(value->valuestring, "1") == 0);
}

/** Log response keys and JSON types without exposing credential values. */
void LogJsonObjectShape(const cJSON* object, const char* operation) {
    if (!cJSON_IsObject(object)) {
        ESP_LOGW(TAG, "%s response root is not an object type=%d", operation,
                 object ? object->type : 0);
        return;
    }
    std::string fields;
    for (const cJSON* item = object->child; item; item = item->next) {
        if (!fields.empty()) fields += ',';
        fields += item->string ? item->string : "(unnamed)";
        fields += ':';
        fields += cJSON_IsString(item) ? "string" : cJSON_IsNumber(item) ? "number" :
                  cJSON_IsBool(item) ? "bool" : cJSON_IsObject(item) ? "object" :
                  cJSON_IsArray(item) ? "array" : cJSON_IsNull(item) ? "null" : "other";
        if (fields.size() > 384) {
            fields += ",...";
            break;
        }
    }
    ESP_LOGW(TAG, "%s response fields=%s", operation, fields.c_str());
}

/** Read WeRead's error code, supporting its observed key spelling variants. */
int JsonErrorCode(const cJSON* root) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    if (!item) item = cJSON_GetObjectItemCaseSensitive(root, "errCode");
    return cJSON_IsNumber(item) ? item->valueint : (cJSON_IsString(item) && item->valuestring ? std::atoi(item->valuestring) : 0);
}

/** Restrict book IDs before using them in paths or request parameters. */
bool ValidBookId(const std::string& id) {
    return !id.empty() && id.size() <= 63 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_';
    });
}

bool ValidArticleId(const std::string& id) {
    return !id.empty() && id.size() < 192 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-' || c == '~';
    });
}

// Read the article index in place. Ignore unrelated metadata without allocating a
// cJSON node and copied key/value strings for every field in the response.
struct ArticleIndexHandler : rapidjson::BaseReaderHandler<rapidjson::UTF8<>, ArticleIndexHandler> {
    enum Node { Other, Root, Groups, Group, Subs, Sub, Review, Info };
    std::array<Node, 32> stack{};
    size_t depth = 0, group_begin = 0;
    std::string_view key;
    std::vector<RemoteArticle>& rows;
    RemoteArticle article;
    uint32_t group_time = 0, groups = 0;
    int api_error = 0;
    bool has_groups = false, wrapped = false;

    explicit ArticleIndexHandler(std::vector<RemoteArticle>& result) : rows(result) {}
    Node node() const { return depth ? stack[depth - 1] : Other; }
    bool Key(const char* value, rapidjson::SizeType size, bool) {
        key = {value, size};
        return true;
    }
    bool container(bool object) {
        if (depth == stack.size()) return false;
        Node next = Other;
        switch (node()) {
        case Other: if (!depth && object) next = Root; break;
        case Root: if (!object && key == "reviews") { next = Groups; has_groups = true; } break;
        case Groups:
            if (object) { next = Group; group_begin = rows.size(); group_time = 0; }
            break;
        case Group: if (!object && key == "subReviews") next = Subs; break;
        case Subs: if (object) { next = Sub; article = {}; wrapped = false; } break;
        case Sub:
            if (object && key == "review") { next = Review; wrapped = true; article = {}; }
            else if (object && !wrapped && key == "mpInfo") next = Info;
            break;
        case Review: if (object && key == "mpInfo") next = Info; break;
        case Info: break;
        }
        stack[depth++] = next;
        key = {};
        return true;
    }
    bool StartObject() { return container(true); }
    bool StartArray() { return container(false); }
    bool EndArray(rapidjson::SizeType size) {
        if (node() == Groups) groups = size;
        --depth;
        key = {};
        return true;
    }
    bool EndObject(rapidjson::SizeType) {
        if (node() == Sub && ValidArticleId(article.review_id)) {
            if (article.title.empty()) article.title = "（无标题文章）";
            rows.push_back(std::move(article));
        } else if (node() == Group && group_time) {
            for (size_t i = group_begin; i < rows.size(); ++i)
                if (!rows[i].create_time) rows[i].create_time = group_time;
        }
        --depth;
        key = {};
        return true;
    }
    bool review() const { return node() == Review || (node() == Sub && !wrapped); }
    bool error_key() const { return node() == Root && (key == "errcode" || key == "errCode"); }
    bool String(const char* value, rapidjson::SizeType size, bool) {
        if (review() && key == "reviewId" && size < 192) article.review_id.assign(value, size);
        else if (node() == Info && key == "title") article.title.assign(value, size);
        else if (error_key()) api_error = std::atoi(value);
        return true;
    }
    bool Double(double value) {
        if (error_key() && value >= INT32_MIN && value <= INT32_MAX) api_error = static_cast<int>(value);
        if (key == "createTime" && value >= 0 && value <= UINT32_MAX) {
            if (review()) article.create_time = static_cast<uint32_t>(value);
            else if (node() == Group) group_time = static_cast<uint32_t>(value);
        }
        return true;
    }
    bool Int(int n) { return Double(n); }
    bool Uint(unsigned n) { return Double(n); }
    bool Int64(int64_t n) { return Double(n); }
    bool Uint64(uint64_t n) { return Double(n); }
};

/** Recursively locate the most recent progress object matching a book ID. */
void FindProgressObject(cJSON* node, const std::string& book_id, cJSON*& best) {
    if (cJSON_IsObject(node)) {
        const std::string id = JsonString(node, "bookId");
        const cJSON* progress = cJSON_GetObjectItemCaseSensitive(node, "progress");
        if (cJSON_IsNumber(progress) && (id.empty() || id == book_id)) best = node;
        for (cJSON* child = node->child; child; child = child->next) FindProgressObject(child, book_id, best);
    } else if (cJSON_IsArray(node)) {
        for (cJSON* child = node->child; child; child = child->next) FindProgressObject(child, book_id, best);
    }
}

/** Identify explicit authentication expiry without treating all 403s as expiry. */
bool IsLoginExpired(const cJSON* root, int status) {
    // WeRead also returns 403 for books the account cannot access. CrossMux
    // treats only the explicit session error (or 401) as an expired login.
    return status == 401 || JsonErrorCode(root) == -2012;
}
}  // namespace

/** @brief Wait for network readiness and record a network error on failure. */
bool WeReadService::EnsureNetwork() {
    if (!Board::GetInstance().EnsureNetworkReady()) {
        last_error_ = Error::kNetwork;
        ESP_LOGW(TAG, "network unavailable for WeRead request");
        return false;
    }
    return true;
}

/** @brief Update recognized WeRead session fields from Set-Cookie without logging values. */
bool WeReadService::UpdateCookies(const std::string& set_cookie) {
    if (set_cookie.empty()) return true;
    const size_t end = set_cookie.find(';');
    const std::string pair = set_cookie.substr(0, end);
    const size_t equals = pair.find('=');
    if (equals == std::string::npos || pair.compare(0, 3, "wr_") != 0) return true;
    const std::string name = pair.substr(0, equals);
    const std::string value = pair.substr(equals + 1);
    if (name == "wr_vid") session_.vid = value;
    else if (name == "wr_skey") session_.skey = value;
    else if (name == "wr_rt") session_.rt = value;
    else return true;
    ESP_LOGI(TAG, "updated session cookie field=%s", name.c_str());
    return true;
}

/**
 * @brief Send one blocking HTTP request with common headers and session cookies.
 * @param method HTTP method.
 * @param path Endpoint path including query parameters; never written to logs.
 * @param body Request body; never written to logs.
 * @param response Receives response body on success.
 * @param status Receives HTTP status code.
 * @param allow_unauthenticated Permit requests before a session is established.
 * @return Transport and response reading succeeded.
 */
bool WeReadService::Request(const char* method, const std::string& path, const std::string& body,
                            std::string& response, int& status, bool allow_unauthenticated,
                            const char* referer, const char* epub_path, bool stream_response_to_file,
                            int timeout_ms) {
    const int64_t started_us = esp_timer_get_time();
    response.clear();
    status = 0;
    if (!allow_unauthenticated && !session_.Valid()) {
        if (!store_.LoadSession(session_) || !session_.Valid()) {
            last_error_ = Error::kLoginRequired;
            ESP_LOGW(TAG, "HTTP request rejected: no valid session method=%s", method);
            return false;
        }
    }
    PowerNeedHold network_hold(PowerNeed::OtaDownload);
    if (!EnsureNetwork()) return false;
    auto* network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) {
        last_error_ = Error::kNetwork;
        ESP_LOGW(TAG, "HTTP client unavailable method=%s", method);
        return false;
    }
    const int effective_timeout_ms = timeout_ms > 0 ? timeout_ms : kRequestTimeoutMs;
    http->SetTimeout(effective_timeout_ms);
    http->SetRequestDeadline(started_us + static_cast<int64_t>(effective_timeout_ms) * 1000);
    ApiApplyCommonHeaders(http.get());
    http->SetHeader("User-Agent", kAgent);
    http->SetHeader("Referer", referer ? referer : kReferer);
    http->SetHeader("Origin", kHost);
    http->SetHeader("Accept", "application/json, text/plain, */*");
    if (session_.Valid()) {
        std::string cookie = "wr_vid=" + session_.vid + "; wr_skey=" + session_.skey;
        if (!session_.rt.empty()) cookie += "; wr_rt=" + session_.rt;
        http->SetHeader("Cookie", cookie);
    }
    if (std::strcmp(method, "POST") == 0) {
        http->SetHeader("Content-Type", "application/json; charset=utf-8");
        http->SetContent(std::string(body));
    }
    http->SetKeepAlive(false);
    if (!http->Open(method, std::string(kHost) + path)) {
        last_error_ = Error::kNetwork;
        constexpr uint32_t k8Bit = MALLOC_CAP_8BIT;
        constexpr uint32_t kPsram8Bit = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        ESP_LOGW(TAG, "HTTP open failed method=%s elapsed_ms=%lld int_free=%u int_largest=%u "
                      "psram_free=%u psram_largest=%u", method,
                 static_cast<long long>((esp_timer_get_time() - started_us) / 1000),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | k8Bit)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | k8Bit)),
                 static_cast<unsigned>(heap_caps_get_free_size(kPsram8Bit)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(kPsram8Bit)));
        return false;
    }
    status = http->GetStatusCode();
    const auto previous_session = session_;
    UpdateCookies(http->GetResponseHeader("Set-Cookie"));
    const std::string content_type = http->GetResponseHeader("Content-Type");
    const size_t body_length = http->GetBodyLength();
    const bool stream_body = stream_response_to_file && status == 200 &&
                             content_type.find("json") == std::string::npos;
    if (stream_body && body_length > kMaxDownloadResponseBytes) {
        http->Close();
        last_error_ = Error::kUnavailable;
        ESP_LOGW(TAG, "download response too large method=%s status=%d bytes=%u", method, status,
                 static_cast<unsigned>(body_length));
        return false;
    }
    if (!epub_path && !stream_response_to_file && body_length > kMaxJsonBytes) {
        http->Close();
        last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "HTTP response too large method=%s status=%d bytes=%u", method, status,
                 static_cast<unsigned>(body_length));
        return false;
    }
    if (!stream_body) {
        response.reserve(std::min<size_t>(body_length, kMaxJsonBytes));
    }
    char chunk[1024];
    std::unique_ptr<FILE, decltype(&fclose)> epub(nullptr, fclose);
    std::unique_ptr<FILE, decltype(&fclose)> streamed(nullptr, fclose);
    if (stream_body) {
        if (epub_path) streamed.reset(fopen(epub_path, "wb"));
        if (!streamed) {
            http->Close();
            last_error_ = Error::kStorage;
            return false;
        }
    }
    size_t received = 0;
    while (streamed || response.size() < kMaxJsonBytes) {
        const int got = http->Read(chunk, sizeof(chunk));
        if (got < 0) {
            http->Close();
            last_error_ = Error::kNetwork;
            ESP_LOGW(TAG, "HTTP body read failed method=%s status=%d", method, status);
            return false;
        }
        if (got == 0) break;
        received += got;
        if (streamed) {
            if (received > kMaxDownloadResponseBytes ||
                fwrite(chunk, 1, static_cast<size_t>(got), streamed.get()) != static_cast<size_t>(got)) {
                http->Close();
                streamed.reset();
                remove(epub_path);
                last_error_ = received > kMaxDownloadResponseBytes ? Error::kUnavailable : Error::kStorage;
                return false;
            }
        } else if (!epub) {
            response.append(chunk, got);
        }
        if (!stream_response_to_file && epub_path && !epub && status == 200 && response.compare(0, 4, "PK\003\004") == 0) {
            epub.reset(fopen(epub_path, "wb"));
            if (!epub || fwrite(response.data(), 1, response.size(), epub.get()) != response.size()) {
                last_error_ = Error::kStorage;
                return false;
            }
            response.clear();
        } else if (epub && fwrite(chunk, 1, got, epub.get()) != static_cast<size_t>(got)) {
            last_error_ = Error::kStorage;
            return false;
        }
    }
    http->Close();
    if (epub && fclose(epub.release()) != 0) {
        last_error_ = Error::kStorage;
        return false;
    }
    if (streamed && fflush(streamed.get()) != 0) {
        http->Close();
        streamed.reset();
        remove(epub_path);
        last_error_ = Error::kStorage;
        return false;
    }
    if (streamed && fclose(streamed.release()) != 0) {
        remove(epub_path);
        last_error_ = Error::kStorage;
        return false;
    }
    if (body_length && received != body_length && epub_path) {
        last_error_ = Error::kNetwork;
        return false;
    }
    if (!stream_response_to_file && response.size() >= kMaxJsonBytes) {
        last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "HTTP response reached size limit method=%s status=%d", method, status);
        return false;
    }
    // A long book can require hundreds of requests. Persist credentials only when they change.
    const bool changed = session_.vid != previous_session.vid || session_.skey != previous_session.skey ||
                         session_.rt != previous_session.rt;
    if (changed && session_.Valid() && !store_.SaveSession(session_)) {
        last_error_ = Error::kStorage;
        ESP_LOGW(TAG, "failed to persist updated session after HTTP request");
        return false;
    }
    last_error_ = Error::kNone;
    ESP_LOGI(TAG, "HTTP request complete method=%s status=%d bytes=%u content_type=%s elapsed_ms=%lld", method, status,
             static_cast<unsigned>(received),
             content_type.empty() ? "(missing)" : content_type.c_str(),
             static_cast<long long>((esp_timer_get_time() - started_us) / 1000));
    return true;
}

bool WeReadService::DownloadCover(const std::string& url, const char* output_path) {
    return DownloadImage(url, kReferer, output_path);
}

/**
 * 下载一张章节图片到临时文件。WeRead 图片可能从 res.weread.qq.com 重定向到腾讯对象存储，
 * 因此这里只允许 WeRead/Tencent CDN HTTPS 主机；Cookie 只发送给 weread.qq.com 子域。
 */
bool WeReadService::DownloadImage(const std::string& url, const char* referer, const char* output_path) {
    if (!output_path || !*output_path) return false;
    if (!session_.Valid() && (!store_.LoadSession(session_) || !session_.Valid())) {
        last_error_ = Error::kLoginRequired;
        return false;
    }
    HttpsUrlParts initial;
    if (!ParseHttpsUrl(url, initial) || !AllowedImageHost(initial.host)) {
        last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "chapter image URL rejected: invalid or untrusted host");
        return false;
    }
    PowerNeedHold network_hold(PowerNeed::OtaDownload);
    std::string current_url = url;
    const int64_t started_us = esp_timer_get_time();
    for (int redirect = 0; redirect <= 4; ++redirect) {
        HttpsUrlParts parts;
        if (!ParseHttpsUrl(current_url, parts) || !AllowedImageHost(parts.host)) {
            last_error_ = Error::kProtocol;
            ESP_LOGW(TAG, "chapter image redirect rejected: untrusted host");
            return false;
        }
        if (!EnsureNetwork()) return false;
        auto* network = Board::GetInstance().GetNetwork();
        auto http = network ? network->CreateHttp(0) : nullptr;
        if (!http) {
            last_error_ = Error::kNetwork;
            return false;
        }
        http->SetTimeout(kRequestTimeoutMs);
        http->SetRequestDeadline(esp_timer_get_time() + static_cast<int64_t>(kRequestTimeoutMs) * 1000);
        ApiApplyCommonHeaders(http.get());
        http->SetHeader("User-Agent", kAgent);
        http->SetHeader("Referer", referer ? referer : kReferer);
        http->SetHeader("Origin", kHost);
        http->SetHeader("Accept", "image/avif,image/webp,image/apng,image/*,*/*;q=0.8");
        if (IsWereadHost(parts.host)) {
            std::string cookie = "wr_vid=" + session_.vid + "; wr_skey=" + session_.skey;
            if (!session_.rt.empty()) cookie += "; wr_rt=" + session_.rt;
            http->SetHeader("Cookie", cookie);
        }
        http->SetKeepAlive(false);
        if (!http->Open("GET", current_url)) {
            last_error_ = Error::kNetwork;
            ESP_LOGW(TAG, "chapter image HTTP open failed host=%s", parts.host.c_str());
            return false;
        }
        const int status = http->GetStatusCode();
        const auto location = http->GetResponseHeader("Location");
        const auto old_session = session_;
        UpdateCookies(http->GetResponseHeader("Set-Cookie"));
        const bool cookies_changed = session_.vid != old_session.vid || session_.skey != old_session.skey ||
                                     session_.rt != old_session.rt;
        if (cookies_changed && session_.Valid() && !store_.SaveSession(session_)) {
            http->Close();
            last_error_ = Error::kStorage;
            ESP_LOGW(TAG, "failed to persist session after chapter image response");
            return false;
        }
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            http->Close();
            if (redirect == 4 || location.empty()) {
                last_error_ = Error::kNetwork;
                ESP_LOGW(TAG, "chapter image redirect limit or missing Location host=%s", parts.host.c_str());
                return false;
            }
            current_url = ResolveRedirect(current_url, location);
            continue;
        }
        if (status != 200) {
            http->Close();
            last_error_ = status == 401 ? Error::kSessionExpired
                                        : status == 403 ? Error::kUnavailable : Error::kNetwork;
            ESP_LOGW(TAG, "chapter image request rejected host=%s status=%d", parts.host.c_str(), status);
            return false;
        }
        const size_t body_length = http->GetBodyLength();
        if (body_length > kMaxImageBytes) {
            http->Close();
            last_error_ = Error::kUnavailable;
            ESP_LOGW(TAG, "chapter image too large host=%s bytes=%u", parts.host.c_str(),
                     static_cast<unsigned>(body_length));
            return false;
        }
        std::unique_ptr<FILE, decltype(&fclose)> file(fopen(output_path, "wb"), fclose);
        if (!file) {
            http->Close();
            last_error_ = Error::kStorage;
            return false;
        }
        char chunk[1024];
        size_t received = 0;
        bool write_ok = true;
        while (received <= kMaxImageBytes) {
            const int got = http->Read(chunk, sizeof(chunk));
            if (got < 0) {
                write_ok = false;
                last_error_ = Error::kNetwork;
                break;
            }
            if (got == 0) break;
            received += static_cast<size_t>(got);
            if (received > kMaxImageBytes || fwrite(chunk, 1, static_cast<size_t>(got), file.get()) !=
                                                   static_cast<size_t>(got)) {
                write_ok = false;
                last_error_ = received > kMaxImageBytes ? Error::kUnavailable : Error::kStorage;
                break;
            }
        }
        http->Close();
        if (fclose(file.release()) != 0) {
            write_ok = false;
            last_error_ = Error::kStorage;
        }
        if (body_length && received != body_length) {
            write_ok = false;
            last_error_ = Error::kNetwork;
        }
        if (!write_ok) {
            remove(output_path);
            ESP_LOGW(TAG, "chapter image body read failed host=%s status=%d bytes=%u", parts.host.c_str(), status,
                     static_cast<unsigned>(received));
            return false;
        }
        last_error_ = Error::kNone;
        ESP_LOGI(TAG, "chapter image downloaded host=%s bytes=%u elapsed_ms=%lld", parts.host.c_str(),
                 static_cast<unsigned>(received),
                 static_cast<long long>((esp_timer_get_time() - started_us) / 1000));
        return true;
    }
    last_error_ = Error::kNetwork;
    return false;
}

/**
 * @brief 获取本次二维码登录使用的 UID。
 * @param qr_url 成功时输出微信确认页 URL。
 * @param error 失败时输出错误类别。
 * @return UID 获取成功时返回 true。
 * @note 网络请求阻塞；只能在后台 worker 任务调用。
 */
bool WeReadService::BeginLogin(std::string& qr_url, Error& error) {
    ESP_LOGI(TAG, "begin QR login");
    qr_url.clear();
    error = Error::kNone;
    if (!store_.EnsureStore()) {
        error = last_error_ = Error::kStorage;
        ESP_LOGW(TAG, "begin QR login failed: local store unavailable");
        return false;
    }
    if (!store_.LoadSession(session_)) session_.Clear();
    std::string response;
    int status = 0;
    if (!Request("GET", "/api/auth/getLoginUid", {}, response, status, true)) {
        error = last_error_;
        return false;
    }
    cJSON* root = cJSON_ParseWithLength(response.c_str(), response.size());
    if (!root) {
        error = last_error_ = Error::kProtocol;
        const char* parse_error = cJSON_GetErrorPtr();
        const size_t offset = parse_error && parse_error >= response.c_str() &&
                                      parse_error <= response.c_str() + response.size()
                                  ? static_cast<size_t>(parse_error - response.c_str())
                                  : response.size();
        ESP_LOGW(TAG, "begin QR login failed: invalid JSON status=%d bytes=%u parse_offset=%u",
                 status, static_cast<unsigned>(response.size()), static_cast<unsigned>(offset));
        return false;
    }
    login_uid_ = JsonStringOrNumber(root, "uid");
    const int code = JsonErrorCode(root);
    cJSON_Delete(root);
    if (status != 200 || login_uid_.empty() || code != 0) {
        error = last_error_ = code == -2012 ? Error::kSessionExpired : Error::kProtocol;
        ESP_LOGW(TAG, "begin QR login failed: unexpected response status=%d api_error=%d uid_present=%d",
                 status, code, login_uid_.empty() ? 0 : 1);
        return false;
    }
    qr_url = std::string(kHost) + "/web/confirm?uid=" + login_uid_;
    ESP_LOGI(TAG, "begin QR login succeeded");
    return true;
}

/**
 * @brief 查询扫码 UID 的状态，并在认证完成后持久化会话。
 * @param error 输出失败原因；等待中保持 kNone。
 * @return 等待、认证成功、二维码过期或失败状态。
 * @note 每次最多执行一个阻塞 HTTP 请求；只能在后台 worker 任务调用。
 */
LoginPoll WeReadService::PollLogin(Error& error) {
    error = Error::kNone;
    if (login_uid_.empty()) {
        error = last_error_ = Error::kLoginRequired;
        ESP_LOGW(TAG, "login poll rejected: no active login UID");
        return LoginPoll::kFailed;
    }
    std::string response;
    int status = 0;
    if (!Request("GET", "/api/auth/getLoginInfo?uid=" + login_uid_ + "&otp=", {}, response, status, true)) {
        error = last_error_;
        return LoginPoll::kFailed;
    }
    cJSON* root = cJSON_ParseWithLength(response.c_str(), response.size());
    if (!root) {
        error = last_error_ = Error::kProtocol;
        const char* parse_error = cJSON_GetErrorPtr();
        const size_t offset = parse_error && parse_error >= response.c_str() &&
                                      parse_error <= response.c_str() + response.size()
                                  ? static_cast<size_t>(parse_error - response.c_str())
                                  : response.size();
        ESP_LOGW(TAG, "login poll failed: invalid JSON status=%d bytes=%u parse_offset=%u",
                 status, static_cast<unsigned>(response.size()), static_cast<unsigned>(offset));
        return LoginPoll::kFailed;
    }
    const int code = JsonErrorCode(root);
    const cJSON* succeed = cJSON_GetObjectItemCaseSensitive(root, "succeed");
    if (!succeed) succeed = cJSON_GetObjectItemCaseSensitive(root, "succ");
    const std::string logic_code = JsonString(root, "logicCode");
    if (status != 200 || code == -2012) {
        cJSON_Delete(root);
        error = last_error_ = code == -2012 ? Error::kSessionExpired : Error::kNetwork;
        ESP_LOGW(TAG, "login poll failed: status=%d api_error=%d", status, code);
        return LoginPoll::kFailed;
    }
    if (!JsonTruthy(succeed)) {
        if (!succeed) {
            ESP_LOGW(TAG, "login poll response missing succeed field status=%d api_error=%d",
                     status, code);
        }
        cJSON_Delete(root);
        if (!logic_code.empty() && logic_code != "LOGIN_TIMEOUT") {
            error = last_error_ = Error::kLoginQrExpired;
            ESP_LOGI(TAG, "login QR expired logic_code=%s", logic_code.c_str());
            return LoginPoll::kExpired;
        }
        return LoginPoll::kWaiting;
    }
    const std::string vid = JsonLoginVid(root);
    const std::string token = JsonString(root, "accessToken");
    if (vid.empty() || token.empty() || vid.size() >= 64 || token.size() >= 384) {
        LogJsonObjectShape(root, "login authenticated");
        const cJSON* web_vid = cJSON_GetObjectItemCaseSensitive(root, "webLoginVid");
        const cJSON* legacy_vid = cJSON_GetObjectItemCaseSensitive(root, "vid");
        const cJSON* access_token = cJSON_GetObjectItemCaseSensitive(root, "accessToken");
        ESP_LOGW(TAG, "login session fields: webLoginVid_type=%d vid_type=%d accessToken_type=%d",
                 web_vid ? web_vid->type : 0, legacy_vid ? legacy_vid->type : 0,
                 access_token ? access_token->type : 0);
    }
    cJSON_Delete(root);
    if (vid.empty() || token.empty() || vid.size() >= 64 || token.size() >= 384) {
        error = last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "login poll failed: incomplete authenticated response vid_present=%d token_present=%d",
                 vid.empty() ? 0 : 1, token.empty() ? 0 : 1);
        return LoginPoll::kFailed;
    }
    const bool changed = session_.vid != vid;
    session_.vid = vid;
    session_.skey = token;
    login_uid_.clear();
    if (!store_.SaveSession(session_) || (changed && !store_.SaveShelf({}))) {
        error = last_error_ = Error::kStorage;
        ESP_LOGW(TAG, "login succeeded remotely but local session persistence failed");
        return LoginPoll::kFailed;
    }
    last_error_ = Error::kNone;
    ESP_LOGI(TAG, "login authenticated; session persisted account_changed=%d", changed ? 1 : 0);
    return LoginPoll::kAuthenticated;
}

/** @brief 检查持久化会话是否有效，不发起网络请求。 */
bool WeReadService::IsLoggedIn() const {
    Session session;
    const bool logged_in = store_.LoadSession(session) && session.Valid();
    ESP_LOGI(TAG, "IsLoggedIn=%d", logged_in ? 1 : 0);
    return logged_in;
}

/** @brief 清除持久化会话和书架缓存。 */
bool WeReadService::Logout() {
    login_uid_.clear();
    session_.Clear();
    const bool session_ok = store_.ClearSession();
    const bool shelf_ok = store_.SaveShelf({});
    const bool ok = session_ok && shelf_ok;
    if (ok) ESP_LOGI(TAG, "logout cleared local session and shelf");
    else ESP_LOGW(TAG, "logout failed: session_clear=%d shelf_clear=%d", session_ok ? 1 : 0, shelf_ok ? 1 : 0);
    return ok;
}

/** @brief 用 refresh token 续期会话并保存服务端返回的 cookie。 */
bool WeReadService::RenewSession() {
    if (session_.rt.empty()) {
        ESP_LOGI(TAG, "session renewal skipped: no refresh token");
        return false;
    }
    ESP_LOGI(TAG, "renewing session");
    std::string response;
    int status = 0;
    const std::string body = "{\"rq\":\"%2Fweb%2Fbook%2Fread\",\"ql\":false}";
    if (!Request("POST", "/web/login/renewal", body, response, status, false)) return false;
    cJSON* root = cJSON_ParseWithLength(response.c_str(), response.size());
    const bool ok = root && status == 200 && JsonErrorCode(root) == 0 &&
                    JsonTruthy(cJSON_GetObjectItemCaseSensitive(root, "succeed") ?
                        cJSON_GetObjectItemCaseSensitive(root, "succeed") : cJSON_GetObjectItemCaseSensitive(root, "succ")) && session_.Valid();
    if (root) cJSON_Delete(root);
    if (!ok) {
        store_.ClearSession();
        session_.Clear();
        last_error_ = Error::kSessionExpired;
        ESP_LOGW(TAG, "session renewal failed; cleared expired session");
        return false;
    }
    const bool saved = store_.SaveSession(session_);
    if (saved) ESP_LOGI(TAG, "session renewal succeeded");
    else ESP_LOGW(TAG, "session renewed but failed to persist it");
    return saved;
}

void WeReadService::ClearSession() {
    session_.Clear();
    if (!store_.ClearSession()) {
        ESP_LOGW(TAG, "failed to remove expired local session");
    }
}

/**
 * @brief 从微信读书同步书架并刷新本地书架缓存。
 * @param out 输出书籍列表；失败时清空。
 * @param error 输出错误类别。
 * @return 同步和本地缓存写入都成功时返回 true。
 * @note 网络请求阻塞；只能在后台 worker 任务调用。
 */
bool WeReadService::SyncShelf(std::vector<RemoteBook>& out, Error& error) {
    ESP_LOGI(TAG, "shelf sync started");
    out.clear();
    error = Error::kNone;
    if (!store_.LoadSession(session_) || !session_.Valid()) {
        error = last_error_ = Error::kLoginRequired;
        ESP_LOGW(TAG, "shelf sync rejected: no valid session");
        return false;
    }
    std::string response;
    int status = 0;
    if (!Request("GET", "/web/shelf/sync", {}, response, status)) {
        error = last_error_;
        return false;
    }
    cJSON* root = cJSON_ParseWithLength(response.c_str(), response.size());
    if (!root) {
        error = last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "shelf sync failed: invalid JSON response");
        return false;
    }
    bool login_expired = IsLoginExpired(root, status);
    if (login_expired) {
        cJSON_Delete(root);
        if (RenewSession() && Request("GET", "/web/shelf/sync", {}, response, status)) root = cJSON_ParseWithLength(response.c_str(), response.size());
        else root = nullptr;
    }
    if (!root) {
        if (login_expired) ClearSession();
        error = last_error_ = last_error_ == Error::kNone ? Error::kSessionExpired : last_error_;
        ESP_LOGW(TAG, "shelf sync failed after session renewal error=%d", static_cast<int>(error));
        return false;
    }
    if (status != 200 || JsonErrorCode(root) != 0) {
        const int api_error = JsonErrorCode(root);
        const bool expired = IsLoginExpired(root, status);
        cJSON_Delete(root);
        if (expired) ClearSession();
        error = last_error_ = expired ? Error::kSessionExpired : Error::kProtocol;
        ESP_LOGW(TAG, "shelf sync failed: status=%d api_error=%d", status, api_error);
        return false;
    }
    const cJSON* books = cJSON_GetObjectItemCaseSensitive(root, "books");
    if (!cJSON_IsArray(books)) {
        cJSON_Delete(root);
        error = last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "shelf sync failed: response has no books array");
        return false;
    }
    for (const cJSON* item = books->child; item; item = item->next) {
        if (!cJSON_IsObject(item)) continue;
        RemoteBook book;
        book.book_id = JsonString(item, "bookId");
        if (!ValidBookId(book.book_id)) continue;
        book.title = JsonString(item, "title");
        book.author = JsonString(item, "author");
        book.cover_url = JsonString(item, "cover");
        book.read_update_time = JsonUint(item, "readUpdateTime");
        out.push_back(std::move(book));
        if (out.size() >= 4096) break;
    }
    cJSON_Delete(root);
    std::vector<RemoteBook> cached_books;
    if (store_.LoadShelf(cached_books)) {
        for (const auto& cached : cached_books) {
            const bool still_remote = std::any_of(out.begin(), out.end(), [&](const RemoteBook& remote) {
                return remote.book_id == cached.book_id;
            });
            if (!still_remote && !store_.ClearBookCache(cached)) {
                out.clear();
                error = last_error_ = Error::kStorage;
                ESP_LOGW(TAG, "shelf sync failed: could not clear removed book cache");
                return false;
            }
        }
    }
    if (!store_.SaveShelf(out)) {
        out.clear();
        error = last_error_ = Error::kStorage;
        ESP_LOGW(TAG, "shelf sync received books but failed to persist cache");
        return false;
    }
    last_error_ = Error::kNone;
    ESP_LOGI(TAG, "shelf sync succeeded books=%u", static_cast<unsigned>(out.size()));
    return true;
}

bool WeReadService::ListArticles(const std::string& account_id, uint32_t offset,
                                 std::vector<RemoteArticle>& out, uint32_t& next_offset, Error& error) try {
    std::lock_guard<std::mutex> operation_lock(operation_mutex_);
    out.clear();
    next_offset = offset;
    error = Error::kNone;
    if (!account_id.starts_with("MP_WXS_") || !ValidBookId(account_id)) {
        error = last_error_ = Error::kInvalidBook;
        return false;
    }
    if (!store_.LoadSession(session_) || !session_.Valid()) {
        error = last_error_ = Error::kLoginRequired;
        return false;
    }
    const std::string path = "/web/mp/articles?bookId=" + account_id + "&offset=" +
                             std::to_string(offset);
    std::string response;
    int status = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!Request("GET", path, {}, response, status)) {
            error = last_error_;
            return false;
        }
        ArticleIndexHandler index(out);
        rapidjson::Reader reader;
        rapidjson::InsituStringStream stream(response.data());
        ESP_LOGI(TAG, "article index parse start bytes=%u", static_cast<unsigned>(response.size()));
        const bool parsed = status != 401 && reader.Parse<rapidjson::kParseInsituFlag>(stream, index);
        if (status == 401 || (parsed && index.api_error == -2012)) {
            out.clear();
            if (!attempt && RenewSession()) continue;
            ClearSession();
            error = last_error_ = Error::kSessionExpired;
            return false;
        }
        if (!parsed || status != 200 || index.api_error || !index.has_groups) {
            out.clear();
            error = last_error_ = parsed && index.api_error ? Error::kApiRejected : Error::kProtocol;
            return false;
        }
        next_offset = offset + index.groups;
        ESP_LOGI(TAG, "article index parsed groups=%u articles=%u", unsigned(index.groups), unsigned(out.size()));
        break;
    }
    std::stable_sort(out.begin(), out.end(), [](const RemoteArticle& a, const RemoteArticle& b) {
        return a.create_time > b.create_time;
    });
    last_error_ = Error::kNone;
    return true;
} catch (const std::bad_alloc&) {
    out.clear();
    next_offset = offset;
    error = last_error_ = Error::kUnavailable;
    ESP_LOGW(TAG, "article index allocation failed");
    return false;
}

/**
 * @brief 获取指定书籍的远端阅读进度，必要时先续期会话。
 * @param book_id 微信读书书籍 ID。
 * @param out 输出进度；没有章节位置时 has_position 为 false。
 * @param error 输出错误类别。
 * @return 请求和响应解析成功时返回 true。
 * @note 网络请求阻塞；只能在后台 worker 任务调用。
 */
bool WeReadService::GetProgress(const std::string& book_id, RemoteProgress& out, Error& error) {
    out = {};
    error = Error::kNone;
    if (!ValidBookId(book_id)) {
        error = last_error_ = Error::kInvalidBook;
        ESP_LOGI(TAG, "GetProgress rejected: invalid book ID");
        return false;
    }
    if (!store_.LoadSession(session_) || !session_.Valid()) {
        error = last_error_ = Error::kLoginRequired;
        ESP_LOGW(TAG, "GetProgress rejected: no valid session");
        return false;
    }
    char path[192];
    std::snprintf(path, sizeof(path), "/web/book/getProgress?bookId=%s&_=%lld", book_id.c_str(),
                  static_cast<long long>(esp_timer_get_time()));
    std::string response;
    int status = 0;
    bool requested = false;
    for (int attempt = 1; attempt <= 2; ++attempt) {
        response.clear();
        status = 0;
        if (Request("GET", path, {}, response, status, false, nullptr, nullptr, false, 3000)) {
            requested = true;
            break;
        }
        if (last_error_ == Error::kNetwork && attempt < 2) {
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        break;
    }
    if (!requested) {
        error = last_error_;
        return false;
    }
    cJSON* root = cJSON_ParseWithLength(response.c_str(), response.size());
    if (!root) {
        error = last_error_ = Error::kProtocol;
        ESP_LOGW(TAG, "GetProgress failed: invalid JSON response");
        return false;
    }
    bool login_expired = IsLoginExpired(root, status);
    if (login_expired) {
        cJSON_Delete(root);
        if (RenewSession() && Request("GET", path, {}, response, status)) root = cJSON_ParseWithLength(response.c_str(), response.size());
        else root = nullptr;
    }
    if (!root || status != 200 || JsonErrorCode(root) != 0) {
        const bool expired = root && IsLoginExpired(root, status);
        if (root) cJSON_Delete(root);
        if (login_expired || expired) ClearSession();
        error = last_error_ = (login_expired || expired) ? Error::kSessionExpired
                                    : last_error_ == Error::kNone ? Error::kProtocol : last_error_;
        ESP_LOGW(TAG, "GetProgress failed after response/renewal error=%d", static_cast<int>(error));
        return false;
    }
    cJSON* candidate = nullptr;
    FindProgressObject(root, book_id, candidate);
    if (candidate) {
        const cJSON* fraction = cJSON_GetObjectItemCaseSensitive(candidate, "progress");
        if (cJSON_IsNumber(fraction) && fraction->valuedouble >= 0 && fraction->valuedouble <= 100) {
            out.fraction = static_cast<float>(fraction->valuedouble / 100.0);
            // The endpoint has returned chapterUid as either a JSON string or
            // an integer; preserve both forms for the WeRead TOC mapping.
            out.chapter_uid = JsonStringOrNumber(candidate, "chapterUid");
            out.chapter_offset = JsonUint(candidate, "chapterOffset");
            out.update_time = JsonUint64(candidate, "updateTime");
            out.has_position = true;
        }
    }
    cJSON_Delete(root);
    last_error_ = Error::kNone;
    ESP_LOGI(TAG, "GetProgress succeeded book=%s has_position=%d progress=%.1f chapter=%s offset=%u update_time=%llu",
             book_id.c_str(), out.has_position ? 1 : 0, out.fraction * 100.0f,
             out.chapter_uid.c_str(), static_cast<unsigned>(out.chapter_offset),
             static_cast<unsigned long long>(out.update_time));
    return true;
}

}  // namespace reader::weread
