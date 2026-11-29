#include "stock_service.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/board/board.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

namespace {
constexpr const char* kTag = "StockQuotes";
constexpr size_t kConfigMaxBytes = 32 * 1024;
constexpr size_t kBatchSize = 50;
constexpr int kHttpTimeoutMs = 12000;
std::mutex s_request_mutex;
StockRequest s_active_request;

std::string Trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool IsDigits(const std::string& value) {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c); });
}

std::string Upper(std::string value) {
    for (char& ch : value) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return value;
}

bool ParseCode(StockQuote& quote, std::string forced_exchange, bool& corrected, bool allow_unqualified_us_prefix) {
    const std::string original = quote.code;
    std::string code = quote.code;
    std::string request_code;
    bool explicit_market_prefix = false;
    if (quote.market == StockMarket::A) {
        std::string prefix;
        if (code.size() > 2) {
            const std::string candidate = Upper(code.substr(0, 2));
            if (candidate == "SH" || candidate == "SZ" || candidate == "BJ") {
                prefix = candidate;
                code.erase(0, 2);
                explicit_market_prefix = true;
            }
        }
        if (!forced_exchange.empty() && !prefix.empty() && prefix != forced_exchange) return false;
        if (prefix.empty()) prefix = std::move(forced_exchange);
        if (code.size() != 6 || !IsDigits(code)) return false;
        if (prefix.empty()) {
            const char first = code[0];
            prefix = (first == '6' || first == '5' || first == '9') ? "SH" :
                     (first == '0' || first == '1' || first == '2' || first == '3') ? "SZ" :
                     (first == '4' || first == '8') ? "BJ" : "";
        }
        if (prefix.empty()) return false;
        quote.code = prefix == "SH" ? "sh" + code : prefix == "SZ" ? "sz" + code : "bj" + code;
        request_code = quote.code;
        quote.currency = "CNY";
    } else if (quote.market == StockMarket::HK) {
        if (code.size() >= 2 && Upper(code.substr(0, 2)) == "HK") {
            code.erase(0, 2);
            explicit_market_prefix = true;
        }
        if (IsDigits(code)) {
            if (code.size() > 5) return false;
            if (code.size() < 5) {
                code.insert(0, 5 - code.size(), '0');
                corrected = true;
            }
        } else {
            if (code.empty() || code.size() > 12 ||
                !std::all_of(code.begin(), code.end(), [](unsigned char c) { return std::isalnum(c); })) return false;
            const std::string normalized = Upper(code);
            if (normalized != code) corrected = true;
            code = normalized;
        }
        quote.code = code;
        request_code = "hk" + code;
        quote.currency = "HKD";
    } else {
        // `US` is also a valid ticker prefix (e.g. USO); qualified rows use `us:`
        // for an explicit prefix, while unqualified full codes may use Tencent's `us` form.
        if (code.size() >= 3 && Upper(code.substr(0, 3)) == "US:") {
            code.erase(0, 3);
            explicit_market_prefix = true;
        } else if (allow_unqualified_us_prefix && code.rfind("us", 0) == 0) {
            code.erase(0, 2);
            explicit_market_prefix = true;
        }
        if (code.empty() || code.size() > 12) return false;
        for (char& ch : code) {
            const unsigned char c = static_cast<unsigned char>(ch);
            if (!(std::isalnum(c) || ch == '.' || ch == '-' || ch == '^' || ch == '_')) return false;
            ch = static_cast<char>(std::toupper(c));
        }
        if (code != quote.code) corrected = true;
        quote.code = code;
        request_code = "us" + code;
        quote.currency = "USD";
    }
    if (explicit_market_prefix && quote.code != original) corrected = true;
    quote.request_code = std::move(request_code);
    return true;
}

bool LoadConfig(std::vector<StockQuote>& quotes, std::string& error, size_t& corrected_lines, size_t& skipped_lines) {
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(SD_PATH_STOCKS_CONFIG, "rb"), &std::fclose);
    if (!file) {
        error = "无法读取股票配置：" SD_PATH_STOCKS_CONFIG;
        return false;
    }
    std::string content;
    content.reserve(2048);
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), file.get()) != nullptr) {
        content += buffer;
        if (content.size() > kConfigMaxBytes) {
            error = "股票配置文件超过 32 KB";
            return false;
        }
    }
    if (std::ferror(file.get())) {
        error = "读取股票配置失败";
        return false;
    }

    size_t line_number = 0;
    size_t start = 0;
    while (start <= content.size()) {
        ++line_number;
        const size_t end = content.find('\n', start);
        std::string line = Trim(content.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (line_number == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            line.erase(0, 3);
            line = Trim(std::move(line));
        }
        if (!line.empty() && line[0] != '#') {
            const size_t comma1 = line.find(',');
            const size_t comma2 = comma1 == std::string::npos ? comma1 : line.find(',', comma1 + 1);
            StockQuote quote;
            std::string market;
            std::string forced_exchange;
            bool row_corrected = false;
            bool inferred_market = false;
            if (comma1 == std::string::npos) {
                ++skipped_lines;
            } else if (comma2 == std::string::npos) {
                // 容错：只有“完整行情代码,名称”时，可从代码前缀或六位A股代码推断市场。
                quote.code = Trim(line.substr(0, comma1));
                quote.name = Trim(line.substr(comma1 + 1));
                const std::string prefix = quote.code.size() >= 2 ? Upper(quote.code.substr(0, 2)) : "";
                if (prefix == "SH" || prefix == "SZ" || prefix == "BJ") {
                    quote.market = StockMarket::A;
                    forced_exchange = prefix;
                } else if (prefix == "HK") quote.market = StockMarket::HK;
                else if (prefix == "US" &&
                         (quote.code.rfind("us", 0) == 0 || quote.code.rfind("US:", 0) == 0))
                    quote.market = StockMarket::US;
                else if (quote.code.size() == 6 && IsDigits(quote.code)) quote.market = StockMarket::A;
                else {
                    ++skipped_lines;
                    goto next_line;
                }
                inferred_market = true;
                row_corrected = true;
            } else {
                market = Upper(Trim(line.substr(0, comma1)));
                quote.code = Trim(line.substr(comma1 + 1, comma2 - comma1 - 1));
                quote.name = Trim(line.substr(comma2 + 1)); // 允许名称自身含逗号。
                if (market == "A" || market == "CN") {
                    quote.market = StockMarket::A;
                    if (market == "CN") row_corrected = true;
                } else if (market == "HK") quote.market = StockMarket::HK;
                else if (market == "US") quote.market = StockMarket::US;
                else if (market == "SH" || market == "SZ" || market == "BJ") {
                    quote.market = StockMarket::A;
                    forced_exchange = market;
                    row_corrected = true;
                } else {
                    ++skipped_lines;
                    goto next_line;
                }
                if (market != Trim(line.substr(0, comma1))) row_corrected = true;
            }
            if (quote.name.empty() || !ParseCode(quote, forced_exchange, row_corrected, inferred_market)) {
                ++skipped_lines;
                goto next_line;
            }
            if (std::any_of(quotes.begin(), quotes.end(), [&](const StockQuote& existing) {
                    return existing.request_code == quote.request_code;
                })) {
                ++skipped_lines;
                goto next_line;
            }
            if (row_corrected) ++corrected_lines;
            quotes.push_back(std::move(quote));
        }
    next_line:
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (quotes.empty()) {
        error = "股票配置中没有可识别的项目，请检查 stocks.txt";
        return false;
    }
    return true;
}

bool ParseNumber(const std::string& text, double& value) {
    if (text.empty()) return false;
    char* end = nullptr;
    value = std::strtod(text.c_str(), &end);
    return end != text.c_str() && *end == '\0' && std::isfinite(value);
}

void ParseResponse(const std::string& body, const std::vector<std::string>& batch_codes,
                   std::vector<StockQuote>& quotes, size_t batch_start) {
    size_t pos = 0;
    while ((pos = body.find("v_", pos)) != std::string::npos) {
        const size_t name_start = pos + 2;
        const size_t equals = body.find("=\"", name_start);
        if (equals == std::string::npos) break;
        const std::string response_code = body.substr(name_start, equals - name_start);
        const size_t payload_start = equals + 2;
        const size_t payload_end = body.find('"', payload_start);
        if (payload_end == std::string::npos) break;
        const auto found = std::find(batch_codes.begin(), batch_codes.end(), response_code);
        if (found != batch_codes.end()) {
            const size_t quote_idx = batch_start + static_cast<size_t>(found - batch_codes.begin());
            std::vector<std::string> fields;
            size_t field_start = payload_start;
            for (size_t i = payload_start; i <= payload_end; ++i) {
                if (i == payload_end || body[i] == '~') {
                    fields.emplace_back(body.substr(field_start, i - field_start));
                    field_start = i + 1;
                }
            }
            // 腾讯 A/HK/US 文本行情中，现价、行情时间、涨跌幅分别位于 3、30、32。
            if (fields.size() > 32) {
                double price = 0, change = 0;
                if (ParseNumber(fields[3], price) && ParseNumber(fields[32], change) && price > 0) {
                    quotes[quote_idx].price = price;
                    quotes[quote_idx].change_percent = change;
                    if (fields.size() > 30) quotes[quote_idx].quote_time = fields[30];
                    quotes[quote_idx].available = true;
                }
            }
        }
        pos = payload_end + 1;
    }
}

bool FetchBatch(const std::vector<std::string>& codes, std::string& body, std::string& error,
                std::string& fetch_time) {
    auto& board = Board::GetInstance();
    if (!board.EnsureNetworkReady()) {
        error = "网络不可用";
        return false;
    }
    auto network = board.GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) {
        error = "无法创建网络请求";
        return false;
    }
    std::string url = "https://qt.gtimg.cn/q=";
    for (size_t i = 0; i < codes.size(); ++i) {
        if (i) url.push_back(',');
        url += codes[i];
    }
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("User-Agent", "Mozilla/5.0");
    http->SetHeader("Referer", "https://gu.qq.com/");
    if (fetch_time.empty()) {
        const time_t now = std::time(nullptr);
        struct tm local_time {};
        char formatted[16];
        if (localtime_r(&now, &local_time) != nullptr && local_time.tm_year >= 120 &&
            std::strftime(formatted, sizeof(formatted), "%H:%M:%S", &local_time)) {
            fetch_time = formatted;
        }
    }
    if (!http->Open("GET", url)) {
        error = "行情请求失败";
        return false;
    }
    const int status = http->GetStatusCode();
    body = http->ReadAll();
    http->Close();
    if (status < 200 || status >= 300 || body.empty()) {
        error = "行情服务返回异常";
        return false;
    }
    return true;
}

void RunRefresh(const StockRequest& result) {
    try {
        PowerNeedHold hold(PowerNeed::OtaDownload);
        if (!LoadConfig(result->quotes, result->error, result->corrected_lines, result->skipped_lines)) {
            result->completed.store(true, std::memory_order_release);
            return;
        }
        std::vector<std::string> codes;
        codes.reserve(result->quotes.size());
        for (auto& quote : result->quotes) {
            codes.push_back(quote.request_code);
        }
        for (size_t offset = 0; offset < codes.size(); offset += kBatchSize) {
            const size_t count = std::min(kBatchSize, codes.size() - offset);
            std::vector<std::string> batch(codes.begin() + offset, codes.begin() + offset + count);
            std::string body, error;
            if (FetchBatch(batch, body, error, result->fetch_time)) {
                ParseResponse(body, batch, result->quotes, offset);
            } else if (result->error.empty()) {
                result->error = std::move(error);
            }
            if (offset + count < codes.size()) vTaskDelay(pdMS_TO_TICKS(200));
        }
    } catch (const std::bad_alloc&) {
        result->error = "内存不足，无法获取行情";
    } catch (...) {
        result->error = "获取行情时发生错误";
    }
    result->completed.store(true, std::memory_order_release);
}
} // namespace

StockRequest StockSubmitRefresh() {
    std::lock_guard<std::mutex> lock(s_request_mutex);
    if (s_active_request && !s_active_request->completed.load(std::memory_order_acquire)) return s_active_request;
    try {
        auto result = std::make_shared<StockFetchResult>();
        s_active_request = result;
        if (TaskExecutor::Schedule([result] { RunRefresh(result); }, TaskDomain::NetworkIo)) return result;
        s_active_request.reset();
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=refresh stage=allocate result=no_memory");
    }
    return {};
}
