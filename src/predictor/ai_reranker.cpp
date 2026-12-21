#include "predictor/ai_reranker.h"
#include "predictor/text_utils.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_map>

namespace linuxcomplete {

namespace {

constexpr std::size_t kMaxResponseBytes = 256 * 1024;

void ensure_curl_global_init() {
    static std::once_flag init_flag;
    std::call_once(init_flag, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

struct CurlSlistGuard {
    curl_slist* list = nullptr;
    ~CurlSlistGuard() {
        if (list) curl_slist_free_all(list);
    }
    CurlSlistGuard() = default;
    CurlSlistGuard(const CurlSlistGuard&) = delete;
    CurlSlistGuard& operator=(const CurlSlistGuard&) = delete;
};

struct CurlHandleGuard {
    CURL* handle = nullptr;
    explicit CurlHandleGuard(CURL* h) : handle(h) {}
    ~CurlHandleGuard() {
        if (handle) curl_easy_cleanup(handle);
    }
    CurlHandleGuard(const CurlHandleGuard&) = delete;
    CurlHandleGuard& operator=(const CurlHandleGuard&) = delete;
};

struct CurlTransferContext {
    std::string body;
    const AiReranker::CancelCheck* is_cancelled = nullptr;
};

size_t curl_write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<CurlTransferContext*>(userdata);
    if (ctx->is_cancelled && *ctx->is_cancelled && (*ctx->is_cancelled)()) {
        return 0;
    }
    const size_t total = size * nmemb;
    if (ctx->body.size() + total > kMaxResponseBytes) {
        return 0;
    }
    ctx->body.append(ptr, total);
    return total;
}

int curl_xferinfo_callback(void* clientp,
                           curl_off_t /*dltotal*/,
                           curl_off_t /*dlnow*/,
                           curl_off_t /*ultotal*/,
                           curl_off_t /*ulnow*/) {
    auto* ctx = static_cast<CurlTransferContext*>(clientp);
    if (ctx->is_cancelled && *ctx->is_cancelled && (*ctx->is_cancelled)()) {
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Thread-safe LRU cache (module-level statics behind functions).
// ---------------------------------------------------------------------------
std::mutex& cache_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, std::vector<std::string>>& ranking_cache() {
    static std::unordered_map<std::string, std::vector<std::string>> cache;
    return cache;
}

std::deque<std::string>& cache_order() {
    static std::deque<std::string> order;
    return order;
}

// ---------------------------------------------------------------------------
// Persistent libcurl HTTP/1.1 keep-alive (and optional Unix socket) transport.
// ---------------------------------------------------------------------------
std::string perform_http_post(CURL* handle,
                              const std::string& endpoint,
                              const std::string& payload,
                              const std::string& api_key,
                              const std::string& unix_socket_path,
                              int timeout_ms,
                              const AiReranker::CancelCheck& is_cancelled) {
    if (!handle) return {};
    if (is_cancelled && is_cancelled()) return {};

    // Preserve libcurl's keep-alive connection pool while clearing per-request options.
    curl_easy_reset(handle);

    CurlSlistGuard headers;
    headers.list = curl_slist_append(headers.list, "Content-Type: application/json");
    headers.list = curl_slist_append(headers.list, "Expect:");
    std::string auth_header;
    if (!api_key.empty()) {
        auth_header = "Authorization: Bearer " + api_key;
        headers.list = curl_slist_append(headers.list, auth_header.c_str());
    }

    CurlTransferContext ctx;
    ctx.is_cancelled = &is_cancelled;

    const long effective_timeout_ms = std::max(50, timeout_ms);
    const long connect_timeout_ms = std::min<long>(effective_timeout_ms, 1000);

    curl_easy_setopt(handle, CURLOPT_URL, endpoint.c_str());
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.list);
    curl_easy_setopt(handle, CURLOPT_POST, 1L);
    curl_easy_setopt(handle, CURLOPT_POSTFIELDS, payload.data());
    curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(handle, CURLOPT_NOPROXY,
                     unix_socket_path.empty() ? "127.0.0.1,localhost,::1,[::1]" : "*");
    curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, effective_timeout_ms);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, curl_write_callback);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, curl_xferinfo_callback);
    curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &ctx);

    if (!unix_socket_path.empty()) {
        curl_easy_setopt(handle, CURLOPT_UNIX_SOCKET_PATH, unix_socket_path.c_str());
    }

    const CURLcode rc = curl_easy_perform(handle);
    if (rc != CURLE_OK) {
        return {};
    }
    return std::move(ctx.body);
}

// ---------------------------------------------------------------------------
// Resolved credentials: the final (api_key, api_base, model) used for a request.
// Priority:
//   1. UI-managed JSON file at config.api_key_file (if exists and valid)
//   2. Environment variable fallback + config defaults
// The file wins so the UI (Quickshell Settings → API Keys) is the source of truth.
// ---------------------------------------------------------------------------
struct ResolvedCredentials {
    std::string api_key;
    std::string api_base;
    std::string model;
    bool from_file = false;
    // Explicit local-only mode — user has opted out of AI via the UI.
    // When true, we never fall through to env var and never make network calls.
    bool force_disabled = false;
};

ResolvedCredentials resolve_credentials(const AiRerankerConfig& config) {
    ResolvedCredentials out;
    out.api_base = config.api_base;
    out.model = config.model;

    // Try UI-managed JSON file first.
    if (!config.api_key_file.empty() && std::filesystem::exists(config.api_key_file)) {
        std::ifstream file(config.api_key_file);
        if (file.is_open()) {
            nlohmann::json parsed = nlohmann::json::parse(file, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) {
                // Explicit local-only mode short-circuits everything.
                const std::string provider = parsed.value("provider", std::string{});
                const bool ai_disabled_flag = parsed.contains("ai_enabled") &&
                                              parsed["ai_enabled"].is_boolean() &&
                                              !parsed["ai_enabled"].get<bool>();
                if (provider == "local" || ai_disabled_flag) {
                    out.force_disabled = true;
                    out.from_file = true;
                    return out;
                }

                if (parsed.contains("api_key") && parsed["api_key"].is_string()) {
                    out.api_key = parsed["api_key"].get<std::string>();
                }
                if (parsed.contains("api_base") && parsed["api_base"].is_string()) {
                    out.api_base = parsed["api_base"].get<std::string>();
                }
                if (parsed.contains("model") && parsed["model"].is_string()) {
                    out.model = parsed["model"].get<std::string>();
                }
                if (!out.api_key.empty()) {
                    out.from_file = true;
                    return out;
                }
            }
        }
    }

    // Fall back to environment variable.
    if (const char* env_key = std::getenv(config.api_key_env.c_str())) {
        if (env_key[0] != '\0') {
            out.api_key = env_key;
        }
    }
    return out;
}

std::string compose_endpoint(const std::string& api_base,
                             const std::string& unix_socket_path,
                             const char* route = "/chat/completions") {
    if (!unix_socket_path.empty() &&
        (api_base.empty() || api_base == "https://api.openai.com/v1")) {
        return std::string("http://localhost/v1") + route;
    }
    std::string base = api_base;
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    return base + route;
}

bool starts_with(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

} // namespace

// ---------------------------------------------------------------------------
// AiReranker implementation
// ---------------------------------------------------------------------------

AiReranker::AiReranker(AiRerankerConfig config) : config_(std::move(config)) {}

bool AiReranker::is_local_endpoint(const std::string& api_base,
                                   const std::string& unix_socket_path) {
    if (!unix_socket_path.empty()) return true;
    return starts_with(api_base, "http://127.0.0.1") ||
           starts_with(api_base, "http://localhost") ||
           starts_with(api_base, "http://[::1]") ||
           starts_with(api_base, "https://127.0.0.1") ||
           starts_with(api_base, "https://localhost") ||
           starts_with(api_base, "https://[::1]");
}

bool AiReranker::is_enabled() const {
    if (!config_.enabled) return false;
    const auto creds = resolve_credentials(config_);
    if (creds.force_disabled) return false;  // explicit local-only mode
    return !creds.api_key.empty() || is_local_endpoint(creds.api_base, config_.unix_socket_path);
}

std::string AiReranker::build_effective_cache_key(const std::vector<Candidate>& candidates,
                                                  const AiRerankRequest& request) const {
    if (config_.mode == "generate") {
        std::ostringstream key;
        key << "gen:" << config_.max_generated_words << '\n'
            << config_.model << '\n'
            << request.context_text << '\n'
            << request.prefix << '\n'
            << (request.sentence_start ? '1' : '0') << '\n'
            << (request.next_word_mode ? '1' : '0');
        return key.str();
    }
    return build_cache_key(candidates, request, config_.model);
}

std::optional<std::vector<Candidate>> AiReranker::try_cached_rerank(
    const std::vector<Candidate>& candidates,
    const AiRerankRequest& request) const {
    if (!config_.enabled) {
        return std::nullopt;
    }
    const bool is_gen = (config_.mode == "generate");
    if (!is_gen && candidates.size() < 2) {
        return std::nullopt;
    }

    const std::string cache_key = build_effective_cache_key(candidates, request);
    std::lock_guard<std::mutex> lock(cache_mutex());
    auto it = ranking_cache().find(cache_key);
    if (it == ranking_cache().end()) {
        return std::nullopt;
    }
    log_debug("cache hit");
    return is_gen ? merge_generated_candidates(candidates, it->second)
                  : apply_ranking(candidates, it->second);
}

std::vector<Candidate> AiReranker::rerank(const std::vector<Candidate>& candidates,
                                          const AiRerankRequest& request) const {
    auto result = rerank_async_job(candidates, request, {}, nullptr, {});
    return result ? std::move(*result) : candidates;
}

std::optional<std::vector<Candidate>> AiReranker::rerank_async_job(
    const std::vector<Candidate>& candidates,
    const AiRerankRequest& request,
    const CancelCheck& is_cancelled,
    void* persistent_curl_handle,
    const TransportFn& transport_override) const {
    const bool is_gen = (config_.mode == "generate");
    if (!is_enabled() || (!is_gen && candidates.size() < 2)) {
        if (config_.debug_logging) {
            log_debug("skip: disabled or insufficient candidates");
        }
        return std::nullopt;
    }

    if (is_cancelled && is_cancelled()) {
        return std::nullopt;
    }

    if (!should_rerank(candidates, request)) {
        log_debug("skip: confidence gating kept local ranking");
        return std::nullopt;
    }

    const std::string cache_key = build_effective_cache_key(candidates, request);
    {
        std::lock_guard<std::mutex> lock(cache_mutex());
        auto it = ranking_cache().find(cache_key);
        if (it != ranking_cache().end()) {
            log_debug("cache hit");
            return is_gen ? merge_generated_candidates(candidates, it->second)
                          : apply_ranking(candidates, it->second);
        }
    }

    if (is_cancelled && is_cancelled()) {
        return std::nullopt;
    }

    const std::string output_text = is_gen
        ? request_generation(request, is_cancelled, persistent_curl_handle, transport_override)
        : request_ranking(candidates, request, is_cancelled, persistent_curl_handle, transport_override);
    if (is_cancelled && is_cancelled()) {
        return std::nullopt;
    }
    if (output_text.empty()) {
        log_debug("fallback: empty AI response");
        return std::nullopt;
    }

    const auto ranked_words = is_gen
        ? parse_generated_continuations(output_text, request, config_.max_generated_words)
        : parse_ranked_words(output_text);
    if (ranked_words.empty()) {
        log_debug("fallback: AI response could not be parsed");
        return std::nullopt;
    }

    {
        std::lock_guard<std::mutex> lock(cache_mutex());
        ranking_cache()[cache_key] = ranked_words;
        cache_order().push_back(cache_key);
        while (cache_order().size() > config_.max_cache_entries) {
            ranking_cache().erase(cache_order().front());
            cache_order().pop_front();
        }
    }

    log_debug(is_gen ? "AI continuation applied" : "AI rerank applied");
    return is_gen ? merge_generated_candidates(candidates, ranked_words)
                  : apply_ranking(candidates, ranked_words);
}

bool AiReranker::should_rerank(const std::vector<Candidate>& candidates,
                               const AiRerankRequest& request) const {
    if (!is_enabled()) {
        return false;
    }
    if (config_.mode == "generate") {
        return request.context_text.size() >= 2;
    }
    if (candidates.size() < 2) {
        return false;
    }

    if (!config_.smart_fallback) {
        return true;
    }

    if (contains_context_sensitive_candidates(candidates)) {
        return true;
    }

    const int gap = candidates[0].score - candidates[1].score;
    if (gap <= config_.uncertainty_gap_threshold) {
        return true;
    }

    if (candidates.size() >= 3) {
        const int spread = candidates[0].score - candidates[2].score;
        if (spread <= config_.uncertainty_gap_threshold * 2) {
            return true;
        }
    }

    return false;
}

std::vector<std::string> AiReranker::parse_ranked_words(const std::string& response_text) {
    nlohmann::json parsed = nlohmann::json::parse(response_text, nullptr, false);
    if (parsed.is_discarded()) {
        return {};
    }

    if (!parsed.contains("ranking") || !parsed["ranking"].is_array()) {
        return {};
    }

    std::vector<std::string> ranked_words;
    for (const auto& entry : parsed["ranking"]) {
        // Preferred shape: plain string array {"ranking": ["word1", "word2", ...]}
        if (entry.is_string()) {
            ranked_words.push_back(entry.get<std::string>());
            continue;
        }
        // Tolerated shape 1: array of objects with "word" field
        // {"ranking": [{"word": "x"}, ...]}  — some models echo the input schema.
        if (entry.is_object() && entry.contains("word") && entry["word"].is_string()) {
            ranked_words.push_back(entry["word"].get<std::string>());
            continue;
        }
        // Tolerated shape 2: nested array [[{"word": "x"}, ...]] — Llama-8b does this.
        if (entry.is_array()) {
            for (const auto& inner : entry) {
                if (inner.is_string()) {
                    ranked_words.push_back(inner.get<std::string>());
                } else if (inner.is_object() && inner.contains("word") && inner["word"].is_string()) {
                    ranked_words.push_back(inner["word"].get<std::string>());
                }
            }
        }
    }
    return ranked_words;
}

std::vector<Candidate> AiReranker::apply_ranking(const std::vector<Candidate>& candidates,
                                                 const std::vector<std::string>& ranked_words) {
    if (candidates.empty() || ranked_words.empty()) {
        return candidates;
    }

    std::vector<Candidate> ranked;
    ranked.reserve(candidates.size());
    std::vector<bool> used(candidates.size(), false);

    for (const auto& preferred : ranked_words) {
        const std::string folded = to_lower_ascii(preferred);
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (used[i]) continue;
            if (to_lower_ascii(candidates[i].word) == folded) {
                ranked.push_back(candidates[i]);
                used[i] = true;
                break;
            }
        }
    }

    for (size_t i = 0; i < candidates.size(); ++i) {
        if (!used[i]) {
            ranked.push_back(candidates[i]);
        }
    }

    return ranked;
}

std::vector<std::string> AiReranker::parse_generated_continuations(
    const std::string& raw_completion,
    const AiRerankRequest& request,
    int max_words) {
    if (raw_completion.empty() || max_words <= 0) return {};

    std::string cleaned = raw_completion;
    // Strip leading quotes/CR/LF.
    while (!cleaned.empty() &&
           (cleaned.front() == '\r' || cleaned.front() == '\n' ||
            cleaned.front() == '"' || cleaned.front() == '`')) {
        cleaned.erase(cleaned.begin());
    }
    // Truncate at first sentence boundary / newline / semicolon.
    for (std::size_t i = 0; i < cleaned.size(); ++i) {
        const char ch = cleaned[i];
        if (ch == '\n' || ch == '\r' || ch == '.' || ch == '!' || ch == '?' || ch == ';') {
            cleaned.resize(i);
            break;
        }
    }
    // Trim trailing spaces and quotes.
    while (!cleaned.empty() &&
           (std::isspace(static_cast<unsigned char>(cleaned.back())) ||
            cleaned.back() == '"' || cleaned.back() == '`')) {
        cleaned.pop_back();
    }
    if (cleaned.empty()) return {};

    auto split_tokens = [](const std::string& text) {
        std::istringstream iss(text);
        std::vector<std::string> out;
        std::string tok;
        while (iss >> tok) {
            while (!tok.empty() && (tok.back() == ',' || tok.back() == ':' || tok.back() == '"')) {
                tok.pop_back();
            }
            if (!tok.empty()) out.push_back(std::move(tok));
        }
        return out;
    };

    std::vector<std::string> out;
    if (request.next_word_mode || request.prefix.empty()) {
        auto tokens = split_tokens(cleaned);
        if (tokens.empty()) return {};
        if (static_cast<int>(tokens.size()) > max_words) {
            tokens.resize(static_cast<std::size_t>(max_words));
        }
        // Emit progressive 1-3 word continuations, longest phrase first.
        for (std::size_t len = tokens.size(); len >= 1; --len) {
            std::string phrase;
            for (std::size_t i = 0; i < len; ++i) {
                if (i > 0) phrase.push_back(' ');
                phrase += tokens[i];
            }
            if (request.sentence_start) {
                phrase = text_utils::capitalize_for_display(phrase);
            }
            out.push_back(std::move(phrase));
        }
        return out;
    }

    // Prefix mode: if completion starts with whitespace, the typed word is already finished.
    if (std::isspace(static_cast<unsigned char>(cleaned.front()))) {
        return {};
    }

    const std::string combined = request.prefix + cleaned;
    auto tokens = split_tokens(combined);
    if (tokens.empty()) return {};
    if (static_cast<int>(tokens.size()) > max_words) {
        tokens.resize(static_cast<std::size_t>(max_words));
    }
    const std::string first_folded = text_utils::fold_for_matching(tokens[0]);
    const std::string prefix_folded = text_utils::fold_for_matching(request.prefix);
    if (first_folded.rfind(prefix_folded, 0) != 0) {
        return {};
    }
    // Skip echoing just the identical prefix with no completion.
    if (tokens.size() == 1 && first_folded == prefix_folded) {
        return {};
    }

    // Offer multi-word continuation (up to 2 words) + single completed word.
    const std::size_t phrase_len = std::min<std::size_t>(tokens.size(), 2);
    if (phrase_len >= 2) {
        std::string phrase = tokens[0] + " " + tokens[1];
        if (request.sentence_start) {
            phrase = text_utils::capitalize_for_display(phrase);
        }
        out.push_back(std::move(phrase));
    }
    if (first_folded != prefix_folded) {
        out.push_back(request.sentence_start
                          ? text_utils::capitalize_for_display(tokens[0])
                          : tokens[0]);
    }
    return out;
}

std::vector<Candidate> AiReranker::merge_generated_candidates(
    const std::vector<Candidate>& tier1,
    const std::vector<std::string>& generated) {
    if (generated.empty()) return tier1;

    std::vector<Candidate> merged;
    merged.reserve(generated.size() + tier1.size());
    std::vector<std::string> seen;
    seen.reserve(generated.size() + tier1.size());

    auto already_seen = [&](const std::string& w) {
        const std::string folded = to_lower_ascii(w);
        return std::find(seen.begin(), seen.end(), folded) != seen.end();
    };

    int gen_score = 1000000;
    for (const auto& g : generated) {
        if (g.empty() || already_seen(g)) continue;
        seen.push_back(to_lower_ascii(g));
        merged.push_back({g, gen_score});
        gen_score -= 100;
    }
    for (const auto& c : tier1) {
        if (already_seen(c.word)) continue;
        seen.push_back(to_lower_ascii(c.word));
        merged.push_back(c);
    }
    return merged;
}

std::string AiReranker::extract_completion_text(const std::string& response_body) {
    nlohmann::json parsed = nlohmann::json::parse(response_body, nullptr, false);
    if (parsed.is_discarded()) {
        return {};
    }
    if (parsed.contains("choices") && parsed["choices"].is_array() &&
        !parsed["choices"].empty()) {
        const auto& choice = parsed["choices"][0];
        if (choice.contains("text") && choice["text"].is_string()) {
            return choice["text"].get<std::string>();
        }
    }
    return extract_chat_content(response_body);
}

std::string AiReranker::build_cache_key(const std::vector<Candidate>& candidates,
                                        const AiRerankRequest& request,
                                        const std::string& model) {
    std::ostringstream key;
    key << model << '\n'
        << request.context_text << '\n'
        << request.prefix << '\n'
        << request.previous_word << '\n'
        << request.last_word << '\n'
        << (request.sentence_start ? '1' : '0') << '\n'
        << (request.next_word_mode ? '1' : '0');

    for (const auto& c : candidates) {
        key << '\n' << c.word << '\t' << c.score;
    }
    return key.str();
}

std::string AiReranker::to_lower_ascii(std::string text) {
    for (auto& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c += 32;
        }
    }
    return text;
}

// ---------------------------------------------------------------------------
// Extracts the assistant's text content from a Chat Completions response.
// Expected path: choices[0].message.content
// ---------------------------------------------------------------------------
std::string AiReranker::extract_chat_content(const std::string& response_body) {
    nlohmann::json parsed = nlohmann::json::parse(response_body, nullptr, false);
    if (parsed.is_discarded()) {
        return {};
    }

    // Chat Completions format: choices[0].message.content
    if (parsed.contains("choices") && parsed["choices"].is_array() &&
        !parsed["choices"].empty()) {
        const auto& choice = parsed["choices"][0];
        if (choice.contains("message") && choice["message"].contains("content") &&
            choice["message"]["content"].is_string()) {
            return choice["message"]["content"].get<std::string>();
        }
    }

    // Fallback: Responses API format (output_text or output[].content[].text)
    if (parsed.contains("output_text") && parsed["output_text"].is_string()) {
        return parsed["output_text"].get<std::string>();
    }

    if (parsed.contains("output") && parsed["output"].is_array()) {
        for (const auto& item : parsed["output"]) {
            if (!item.contains("content") || !item["content"].is_array()) continue;
            for (const auto& content : item["content"]) {
                if (content.contains("text") && content["text"].is_string()) {
                    return content["text"].get<std::string>();
                }
            }
        }
    }

    return {};
}

bool AiReranker::contains_context_sensitive_candidates(const std::vector<Candidate>& candidates) const {
    for (const auto& c : candidates) {
        if (c.word.find(' ') != std::string::npos ||
            c.word.find('\'') != std::string::npos) {
            return true;
        }
    }
    return false;
}

void AiReranker::log_debug(const std::string& message) const {
    if (config_.debug_logging) {
        std::cerr << "[SmartComplete][AI] " << message << std::endl;
    }
}

// ---------------------------------------------------------------------------
// Sends a reranking request to the OpenAI-compatible Chat Completions API
// using persistent libcurl HTTP/1.1 keep-alive (or optional Unix socket).
// ---------------------------------------------------------------------------
std::string AiReranker::request_ranking(const std::vector<Candidate>& candidates,
                                        const AiRerankRequest& request,
                                        const CancelCheck& is_cancelled,
                                        void* persistent_curl_handle,
                                        const TransportFn& transport_override) const {
    const auto creds = resolve_credentials(config_);
    if (creds.force_disabled) {
        return {};
    }
    const bool local = is_local_endpoint(creds.api_base, config_.unix_socket_path);
    if (creds.api_key.empty() && !local) {
        return {};
    }
    if (creds.from_file) {
        log_debug("using credentials from api_key_file (provider: " + creds.api_base + ", model: " + creds.model + ")");
    }

    // Allow test injection for regression tests (no network call).
    if (const char* test_response = std::getenv("LINUXCOMPLETE_AI_TEST_RESPONSE")) {
        return test_response;
    }

    // Build candidate list for the prompt.
    nlohmann::json candidate_rows = nlohmann::json::array();
    for (const auto& c : candidates) {
        candidate_rows.push_back({{"word", c.word}, {"score", c.score}});
    }

    const std::string mode = request.next_word_mode ? "next_word" : "prefix";
    std::string context_line =
        "mode=" + mode +
        ", prefix=" + request.prefix +
        ", previous_word=" + request.previous_word +
        ", last_word=" + request.last_word +
        ", sentence_start=" + std::string(request.sentence_start ? "true" : "false");
    if (!request.context_text.empty()) {
        context_line += ", context=" + request.context_text;
    }

    nlohmann::json payload = {
        {"model", creds.model},
        {"messages", nlohmann::json::array({
            {
                {"role", "system"},
                {"content",
                 "You rerank autocomplete candidates. Prefer grammatical, natural, and contextually "
                 "likely choices. Preserve only existing candidate words. "
                 "Return strict JSON with this exact shape: "
                 "{\"ranking\": [\"word1\", \"word2\", \"word3\"]} — a flat array of WORDS as strings, "
                 "ordered from best to worst. Do not return objects, do not include scores, "
                 "do not add markdown code fences, do not add any explanation."}
            },
            {
                {"role", "user"},
                {"content",
                 "Context: " + context_line +
                 "\nCandidates: " + candidate_rows.dump() +
                 "\nRank the candidates from best to worst for natural autocomplete in this exact "
                 "context. Consider grammar, collocations, contractions, typo recovery, and "
                 "conversational fluency. Do not invent new candidates. Return JSON only."}
            }
        })},
        {"max_tokens", 120},
        {"temperature", 0.3}
    };

    const std::string payload_str = payload.dump();
    const std::string endpoint = compose_endpoint(creds.api_base, config_.unix_socket_path);

    log_debug("sending rerank request to " + endpoint + " (" + std::to_string(candidates.size()) + " candidates)");

    std::string response_body;
    if (transport_override) {
        response_body = transport_override(endpoint, payload_str, creds.api_key,
                                           config_.unix_socket_path, config_.timeout_ms,
                                           is_cancelled);
    } else if (persistent_curl_handle) {
        response_body = perform_http_post(static_cast<CURL*>(persistent_curl_handle),
                                          endpoint, payload_str, creds.api_key,
                                          config_.unix_socket_path, config_.timeout_ms,
                                          is_cancelled);
    } else {
        ensure_curl_global_init();
        CurlHandleGuard guard(curl_easy_init());
        response_body = perform_http_post(guard.handle, endpoint, payload_str, creds.api_key,
                                          config_.unix_socket_path, config_.timeout_ms,
                                          is_cancelled);
    }

    if (response_body.empty()) {
        log_debug("HTTP transport returned empty response (error, cancelled, or timeout)");
        return {};
    }

    // Surface API error objects in the debug log instead of silently swallowing them.
    {
        nlohmann::json probe = nlohmann::json::parse(response_body, nullptr, false);
        if (!probe.is_discarded() && probe.contains("error") && probe["error"].is_object()) {
            const auto& err = probe["error"];
            const std::string code = err.value("code", err.value("type", std::string{"unknown"}));
            const std::string message = err.value("message", std::string{"(no message)"});
            log_debug("AI API error [" + code + "]: " + message);
            return {};
        }
    }

    return extract_chat_content(response_body);
}

std::string AiReranker::request_generation(const AiRerankRequest& request,
                                           const CancelCheck& is_cancelled,
                                           void* persistent_curl_handle,
                                           const TransportFn& transport_override) const {
    const auto creds = resolve_credentials(config_);
    if (creds.force_disabled) {
        return {};
    }
    const bool local = is_local_endpoint(creds.api_base, config_.unix_socket_path);
    if (creds.api_key.empty() && !local) {
        return {};
    }

    if (const char* test_response = std::getenv("LINUXCOMPLETE_AI_TEST_RESPONSE")) {
        return test_response;
    }

    const int max_tokens = std::clamp(config_.max_generated_words * 4, 6, 16);
    nlohmann::json payload = {
        {"model", creds.model},
        {"prompt", request.context_text},
        {"max_tokens", max_tokens},
        {"temperature", 0.0},
        {"stop", nlohmann::json::array({"\n", ".", "!", "?", ";"})}
    };

    const std::string payload_str = payload.dump();
    const std::string endpoint =
        compose_endpoint(creds.api_base, config_.unix_socket_path, "/completions");

    log_debug("sending completion request to " + endpoint);

    std::string response_body;
    if (transport_override) {
        response_body = transport_override(endpoint, payload_str, creds.api_key,
                                           config_.unix_socket_path, config_.timeout_ms,
                                           is_cancelled);
    } else if (persistent_curl_handle) {
        response_body = perform_http_post(static_cast<CURL*>(persistent_curl_handle),
                                          endpoint, payload_str, creds.api_key,
                                          config_.unix_socket_path, config_.timeout_ms,
                                          is_cancelled);
    } else {
        ensure_curl_global_init();
        CurlHandleGuard guard(curl_easy_init());
        response_body = perform_http_post(guard.handle, endpoint, payload_str, creds.api_key,
                                          config_.unix_socket_path, config_.timeout_ms,
                                          is_cancelled);
    }

    if (response_body.empty()) {
        log_debug("completion transport returned empty response");
        return {};
    }

    nlohmann::json probe = nlohmann::json::parse(response_body, nullptr, false);
    if (!probe.is_discarded() && probe.contains("error") && probe["error"].is_object()) {
        const auto& err = probe["error"];
        const std::string code = err.value("code", err.value("type", std::string{"unknown"}));
        const std::string message = err.value("message", std::string{"(no message)"});
        log_debug("AI completion API error [" + code + "]: " + message);
        return {};
    }

    return extract_completion_text(response_body);
}

// ---------------------------------------------------------------------------
// AsyncAiReranker implementation
// ---------------------------------------------------------------------------

AsyncAiReranker::AsyncAiReranker(AiRerankerConfig config,
                                 AiReranker::TransportFn transport_override)
    : config_(std::move(config)),
      reranker_(config_),
      transport_override_(std::move(transport_override)) {}

AsyncAiReranker::~AsyncAiReranker() {
    shutdown();
}

bool AsyncAiReranker::is_enabled() const {
    return reranker_.is_enabled();
}

bool AsyncAiReranker::should_rerank(const std::vector<Candidate>& candidates,
                                    const AiRerankRequest& request) const {
    return reranker_.should_rerank(candidates, request);
}

std::optional<std::vector<Candidate>> AsyncAiReranker::try_cached_rerank(
    const std::vector<Candidate>& candidates,
    const AiRerankRequest& request) const {
    return reranker_.try_cached_rerank(candidates, request);
}

void AsyncAiReranker::submit(uint64_t generation,
                             std::vector<Candidate> candidates,
                             AiRerankRequest request,
                             CompletionCallback on_complete) {
    if (stop_.load(std::memory_order_acquire)) return;

    const auto ready_at =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, config_.debounce_ms));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_.load(std::memory_order_acquire)) return;
        const uint64_t current = latest_generation_.load(std::memory_order_relaxed);
        if (generation < current) return;
        latest_generation_.store(generation, std::memory_order_release);

        if (!worker_started_) {
            worker_started_ = true;
            worker_ = std::thread([this]() { worker_loop(); });
        }

        pending_ = PendingJob{
            generation,
            std::move(candidates),
            std::move(request),
            ready_at,
            std::move(on_complete),
        };
    }
    cv_.notify_one();
}

void AsyncAiReranker::cancel(uint64_t new_generation) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t current = latest_generation_.load(std::memory_order_relaxed);
        if (new_generation > current) {
            latest_generation_.store(new_generation, std::memory_order_release);
        }
        pending_.reset();
    }
    cv_.notify_one();
}

void AsyncAiReranker::shutdown() {
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_.store(true, std::memory_order_release);
        latest_generation_.fetch_add(1, std::memory_order_release);
        pending_.reset();
        if (worker_started_ && worker_.joinable()) {
            to_join = std::move(worker_);
        }
    }
    cv_.notify_all();
    if (to_join.joinable()) {
        to_join.join();
    }
}

void AsyncAiReranker::worker_loop() {
    CURL* curl_handle = nullptr;
    if (!transport_override_) {
        ensure_curl_global_init();
        curl_handle = curl_easy_init();
    }
    CurlHandleGuard guard(curl_handle);

    while (true) {
        PendingJob job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() {
                return stop_.load(std::memory_order_acquire) || pending_.has_value();
            });
            if (stop_.load(std::memory_order_acquire)) {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now < pending_->ready_at) {
                const auto deadline = pending_->ready_at;
                cv_.wait_until(lock, deadline, [this, deadline]() {
                    return stop_.load(std::memory_order_acquire) ||
                           !pending_.has_value() ||
                           pending_->ready_at != deadline;
                });
                continue;
            }
            job = std::move(*pending_);
            pending_.reset();
        }

        const auto is_cancelled = [this, gen = job.generation]() {
            return stop_.load(std::memory_order_acquire) ||
                   latest_generation_.load(std::memory_order_acquire) != gen;
        };

        if (is_cancelled()) continue;

        auto ranked = reranker_.rerank_async_job(
            job.candidates, job.request, is_cancelled, guard.handle, transport_override_);

        if (is_cancelled() || !ranked.has_value()) continue;

        if (job.on_complete) {
            job.on_complete(job.generation, std::move(*ranked));
        }
    }
}

} // namespace linuxcomplete
