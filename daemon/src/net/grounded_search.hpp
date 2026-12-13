#pragma once
#include "utils/json_min.hpp"
#include "net/http_client.hpp"
#include <functional>

namespace openstation {
struct SearchOptions {
    std::string openai_key;
    std::string gemini_key;
    // auto prefers OpenAI when configured; Gemini-only installations use Google.
    std::string provider = "auto";
    std::string openai_model = "gpt-5.4";
    std::string google_model = "gemini-3.5-flash-lite";
    std::string google_connect_host;
    int timeout_ms = 22000;
};
using SearchTransport = std::function<HttpClientResponse(const HttpClientRequest&)>;
json::Value grounded_web_search(const SearchOptions& options, const std::string& query,
                               const std::string& original_question = "", int count = 5,
                               const std::atomic<bool>* abort_req = nullptr,
                               SearchTransport transport = http_perform);
} // namespace openstation
