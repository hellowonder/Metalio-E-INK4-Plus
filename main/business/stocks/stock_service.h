#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

enum class StockMarket : std::uint8_t { A, HK, US };

struct StockQuote {
    StockMarket market = StockMarket::A;
    std::string code;
    std::string name;
    std::string currency;
    double price = 0;
    double change_percent = 0;
    std::string quote_time;
    std::string request_code;
    bool available = false;
};

struct StockFetchResult {
    std::atomic<bool> completed{false};
    std::vector<StockQuote> quotes;
    std::string error;
    std::string fetch_time;
    size_t corrected_lines = 0;
    size_t skipped_lines = 0;
};

using StockRequest = std::shared_ptr<StockFetchResult>;

/** Start a refresh, or join the current in-flight refresh. Empty means task scheduling failed. */
StockRequest StockSubmitRefresh();
