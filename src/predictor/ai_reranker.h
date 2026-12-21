#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "predictor/trie.h"

namespace linuxcomplete {

struct AiRerankerConfig {
    bool enabled = false;
    bool smart_fallback = true;
    bool debug_logging = false;
    std::string model = "gpt-4o-mini";
    int timeout_ms = 1200;
    int uncertainty_gap_threshold = 160;
    std::size_t max_cache_entries = 128;
    // Base URL for the OpenAI-compatible API (everything before /chat/completions).
    // Defaults to OpenAI; switch to Groq / Ollama / OpenRouter / llama-server without code changes.
    std::string api_base = "https://api.openai.com/v1";
    // Name of the environment variable that holds the API key.
    // Defaults to OPENAI_API_KEY; use GROQ_API_KEY for Groq, etc.
    std::string api_key_env = "OPENAI_API_KEY";
    // Optional: JSON file managed by the UI (e.g. Quickshell Settings → API Keys).
    // When present and valid, overrides model / api_base / api_key from env.
    // Expected shape:
    //   { "provider": "groq", "model": "llama-3.3-70b-versatile",
    //     "api_base": "https://api.groq.com/openai/v1", "api_key": "gsk_..." }
    // File is read on every request (cheap — small file, kernel caches).
    std::string api_key_file = "";
    // Debounce delay before sending an async Tier 2 request after a keystroke.
    int debounce_ms = 100;
    // Optional Unix domain socket path for a local inference daemon (e.g. llama-server).
    std::string unix_socket_path = "";
    // Tier 2 mode: "rerank" (reorder Tier 1) or "generate" (1-3 word continuations via /v1/completions).
    std::string mode = "rerank";
    int max_generated_words = 3;
};

struct AiRerankRequest {
    std::string prefix;
    std::string previous_word;
    std::string last_word;
    bool sentence_start = false;
    bool next_word_mode = false;
    std::string context_text = "";
};

class AiReranker {
public:
    using CancelCheck = std::function<bool()>;
    using TransportFn = std::function<std::string(
        const std::string& endpoint,
        const std::string& payload,
        const std::string& api_key,
        const std::string& unix_socket_path,
        int timeout_ms,
        const CancelCheck& is_cancelled)>;

    explicit AiReranker(AiRerankerConfig config);

    bool is_enabled() const;
    std::vector<Candidate> rerank(const std::vector<Candidate>& candidates,
                                  const AiRerankRequest& request) const;
    std::optional<std::vector<Candidate>> try_cached_rerank(
        const std::vector<Candidate>& candidates,
        const AiRerankRequest& request) const;
    std::optional<std::vector<Candidate>> rerank_async_job(
        const std::vector<Candidate>& candidates,
        const AiRerankRequest& request,
        const CancelCheck& is_cancelled,
        void* persistent_curl_handle = nullptr,
        const TransportFn& transport_override = {}) const;
    bool should_rerank(const std::vector<Candidate>& candidates,
                       const AiRerankRequest& request) const;

    static std::vector<std::string> parse_ranked_words(const std::string& response_text);
    static std::vector<Candidate> apply_ranking(const std::vector<Candidate>& candidates,
                                                const std::vector<std::string>& ranked_words);
    static std::vector<std::string> parse_generated_continuations(const std::string& raw_completion,
                                                                  const AiRerankRequest& request,
                                                                  int max_words = 3);
    static std::vector<Candidate> merge_generated_candidates(const std::vector<Candidate>& tier1,
                                                             const std::vector<std::string>& generated);
    static std::string extract_completion_text(const std::string& response_body);
    static std::string build_cache_key(const std::vector<Candidate>& candidates,
                                       const AiRerankRequest& request,
                                       const std::string& model);
    static bool is_local_endpoint(const std::string& api_base,
                                  const std::string& unix_socket_path);

private:
    AiRerankerConfig config_;

    static std::string to_lower_ascii(std::string text);
    static std::string extract_chat_content(const std::string& response_body);
    bool contains_context_sensitive_candidates(const std::vector<Candidate>& candidates) const;
    void log_debug(const std::string& message) const;
    std::string build_effective_cache_key(const std::vector<Candidate>& candidates,
                                          const AiRerankRequest& request) const;
    std::string request_ranking(const std::vector<Candidate>& candidates,
                                const AiRerankRequest& request,
                                const CancelCheck& is_cancelled,
                                void* persistent_curl_handle,
                                const TransportFn& transport_override) const;
    std::string request_generation(const AiRerankRequest& request,
                                   const CancelCheck& is_cancelled,
                                   void* persistent_curl_handle,
                                   const TransportFn& transport_override) const;
};

class AsyncAiReranker {
public:
    using CompletionCallback = std::function<void(uint64_t generation, std::vector<Candidate> ranked)>;

    explicit AsyncAiReranker(AiRerankerConfig config,
                             AiReranker::TransportFn transport_override = {});
    ~AsyncAiReranker();

    AsyncAiReranker(const AsyncAiReranker&) = delete;
    AsyncAiReranker& operator=(const AsyncAiReranker&) = delete;
    AsyncAiReranker(AsyncAiReranker&&) = delete;
    AsyncAiReranker& operator=(AsyncAiReranker&&) = delete;

    bool is_enabled() const;
    bool should_rerank(const std::vector<Candidate>& candidates,
                       const AiRerankRequest& request) const;
    std::optional<std::vector<Candidate>> try_cached_rerank(
        const std::vector<Candidate>& candidates,
        const AiRerankRequest& request) const;

    void submit(uint64_t generation,
                std::vector<Candidate> candidates,
                AiRerankRequest request,
                CompletionCallback on_complete);
    void cancel(uint64_t new_generation);
    void shutdown();

private:
    struct PendingJob {
        uint64_t generation = 0;
        std::vector<Candidate> candidates;
        AiRerankRequest request;
        std::chrono::steady_clock::time_point ready_at;
        CompletionCallback on_complete;
    };

    AiRerankerConfig config_;
    AiReranker reranker_;
    AiReranker::TransportFn transport_override_;

    std::atomic<uint64_t> latest_generation_{0};
    std::atomic<bool> stop_{false};

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<PendingJob> pending_;
    std::thread worker_;
    bool worker_started_ = false;

    void worker_loop();
};

} // namespace linuxcomplete
