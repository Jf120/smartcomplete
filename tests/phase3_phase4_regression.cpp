#include "predictor/ai_reranker.h"
#include "predictor/predictor.h"
#include "predictor/text_utils.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

int failures = 0;
#define EXPECT(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL line " << __LINE__ << ": " << (msg) << '\n';    \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

struct TempHome {
    bool existed = std::getenv("HOME") != nullptr;
    std::string old = existed ? std::getenv("HOME") : "";
    fs::path path;
    TempHome() {
        auto pattern = (fs::temp_directory_path() / "smartcomplete-p34-XXXXXX").string();
        std::vector<char> bytes(pattern.begin(), pattern.end());
        bytes.push_back('\0');
        auto* result = mkdtemp(bytes.data());
        if (!result) throw std::runtime_error("mkdtemp failed");
        path = result;
        setenv("HOME", result, 1);
    }
    ~TempHome() {
        if (existed) setenv("HOME", old.c_str(), 1);
        else unsetenv("HOME");
        fs::remove_all(path);
    }
};

class MockCompletionsServer {
public:
    explicit MockCompletionsServer(std::string completion_text)
        : completion_text_(std::move(completion_text)) {
        listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        listen(listen_fd_, 8);
        thread_ = std::thread([this]() { run(); });
    }

    ~MockCompletionsServer() {
        stop_.store(true);
        if (listen_fd_ >= 0) {
            shutdown(listen_fd_, SHUT_RDWR);
            close(listen_fd_);
            listen_fd_ = -1;
        }
        if (thread_.joinable()) thread_.join();
    }

    std::string api_base() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/v1";
    }
    int request_count() const { return request_count_.load(); }
    std::string last_path() const {
        std::lock_guard<std::mutex> lock(mu_);
        return last_path_;
    }

private:
    int listen_fd_ = -1;
    int port_ = 0;
    std::string completion_text_;
    std::atomic<bool> stop_{false};
    std::atomic<int> request_count_{0};
    mutable std::mutex mu_;
    std::string last_path_;
    std::thread thread_;

    void run() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            if (poll(&pfd, 1, 20) <= 0) continue;
            int fd = accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) continue;
            std::string leftover;
            while (!stop_.load()) {
                std::string path;
                bool got = false;
                while (!stop_.load()) {
                    const auto he = leftover.find("\r\n\r\n");
                    if (he != std::string::npos) {
                        const auto sp1 = leftover.find(' ');
                        const auto sp2 = sp1 != std::string::npos ? leftover.find(' ', sp1 + 1) : std::string::npos;
                        if (sp1 != std::string::npos && sp2 != std::string::npos) {
                            path = leftover.substr(sp1 + 1, sp2 - sp1 - 1);
                        }
                        std::string lower = leftover.substr(0, he);
                        for (auto& c : lower) if (c >= 'A' && c <= 'Z') c += 32;
                        std::size_t cl = 0;
                        const auto p = lower.find("content-length:");
                        if (p != std::string::npos) {
                            const auto le = lower.find("\r\n", p);
                            cl = static_cast<std::size_t>(std::stoul(lower.substr(p + 15, le - (p + 15))));
                        }
                        if (leftover.size() >= he + 4 + cl) {
                            leftover.erase(0, he + 4 + cl);
                            got = true;
                            break;
                        }
                    }
                    pollfd cpfd{fd, POLLIN, 0};
                    if (poll(&cpfd, 1, 20) < 0) goto done_client;
                    if (cpfd.revents & POLLIN) {
                        char buf[4096];
                        const ssize_t n = recv(fd, buf, sizeof(buf), 0);
                        if (n <= 0) goto done_client;
                        leftover.append(buf, static_cast<std::size_t>(n));
                    }
                }
                if (!got) break;
                request_count_.fetch_add(1);
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    last_path_ = path;
                }
                nlohmann::json resp = {
                    {"choices", nlohmann::json::array({
                        {{"text", completion_text_}}
                    })}
                };
                const std::string body = resp.dump();
                const std::string http =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                    "Connection: keep-alive\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\n\r\n" + body;
                std::size_t sent = 0;
                while (sent < http.size()) {
                    const ssize_t n = send(fd, http.data() + sent, http.size() - sent, MSG_NOSIGNAL);
                    if (n <= 0) goto done_client;
                    sent += static_cast<std::size_t>(n);
                }
            }
        done_client:
            close(fd);
        }
    }
};

void test_phase3_generative_mode() {
    // 1. Parsing unit checks (next-word and prefix modes).
    {
        linuxcomplete::AiRerankRequest next_req{"", "see", "you", false, true, "I will see you "};
        const auto parsed = linuxcomplete::AiReranker::parse_generated_continuations(
            " tomorrow morning early. Extra ignored", next_req, 3);
        EXPECT(parsed.size() == 3, "next-word mode emits 3 progressive continuations");
        EXPECT(parsed[0] == "tomorrow morning early", "longest phrase first");
        EXPECT(parsed[1] == "tomorrow morning", "2-word phrase second");
        EXPECT(parsed[2] == "tomorrow", "1-word fallback third");

        const auto merged = linuxcomplete::AiReranker::merge_generated_candidates(
            {{"tomorrow", 200}, {"soon", 150}}, parsed);
        EXPECT(merged.size() == 4, "merges and deduplicates case-insensitively");
        EXPECT(merged[0].word == "tomorrow morning early", "generated stays first");
        EXPECT(merged.back().word == "soon", "unique Tier 1 candidate preserved");
    }
    {
        linuxcomplete::AiRerankRequest prefix_req{"tomor", "see", "you", false, false, "see you tomor"};
        const auto parsed = linuxcomplete::AiReranker::parse_generated_continuations(
            "row morning\nignored", prefix_req, 3);
        EXPECT(parsed.size() == 2, "prefix mode emits 2-word + single-word completions");
        EXPECT(parsed[0] == "tomorrow morning", "prefix multi-word completion matches prefix");
        EXPECT(parsed[1] == "tomorrow", "prefix single-word completion matches prefix");

        const auto skipped = linuxcomplete::AiReranker::parse_generated_continuations(
            " morning", prefix_req, 3);
        EXPECT(skipped.empty(), "leading space means typed word already ended");
    }

    // 2. End-to-end /v1/completions loopback request + caching (even with 0 Tier 1 candidates!).
    {
        unsetenv("OPENAI_API_KEY");
        MockCompletionsServer server(" tomorrow morning!");
        linuxcomplete::AiRerankerConfig cfg;
        cfg.enabled = true;
        cfg.smart_fallback = false;
        cfg.model = "qwen2-0.5b-instruct-int4-ov";
        cfg.timeout_ms = 1000;
        cfg.api_base = server.api_base();
        cfg.debounce_ms = 0;
        cfg.mode = "generate";
        cfg.max_generated_words = 3;

        linuxcomplete::AiReranker reranker(cfg);
        linuxcomplete::AiRerankRequest req{"", "see", "you", false, true, "I will see you "};
        EXPECT(reranker.should_rerank({}, req), "generate mode fires even with 0 Tier 1 hits");

        const auto first = reranker.rerank({}, req);
        EXPECT(!first.empty(), "generate mode returned continuations");
        EXPECT(first[0].word == "tomorrow morning", "first generated continuation matches");
        EXPECT(server.last_path() == "/v1/completions", "generate mode hits /v1/completions");

        // Second identical request should hit LRU cache instead of the server.
        const auto second = reranker.rerank({}, req);
        EXPECT(!second.empty() && second[0].word == "tomorrow morning", "cached generation reused");
        EXPECT(server.request_count() == 1, "cache prevented duplicate /v1/completions request");
    }
}

bool has_word(const std::vector<linuxcomplete::Candidate>& list, const std::string& target) {
    const std::string t = linuxcomplete::text_utils::to_lower_ascii(target);
    for (const auto& c : list) {
        if (linuxcomplete::text_utils::to_lower_ascii(c.word) == t) return true;
    }
    return false;
}

void test_phase4_bilingual_en_es() {
    EXPECT(linuxcomplete::text_utils::fold_for_matching("Mañana") == "manana",
           "fold_for_matching folds ñ");
    EXPECT(linuxcomplete::text_utils::fold_for_matching("información") == "informacion",
           "fold_for_matching folds ó");
    EXPECT(linuxcomplete::text_utils::fold_for_matching("También") == "tambien",
           "fold_for_matching folds é");

    TempHome home;
    linuxcomplete::PredictorConfig cfg;
    cfg.dict_dir = std::string(PHASE34_DATA_DIR) + "/dict";
    cfg.user_dict_path = (home.path / "user/learned.txt").string();
    cfg.max_candidates = 5;
    cfg.languages = {"en", "es"};
    cfg.ai_rerank_enabled = false;

    linuxcomplete::Predictor p(cfg);
    EXPECT(p.init(), "bilingual predictor initializes");

    // Accent-insensitive Spanish prefix completion on US keyboard.
    EXPECT(has_word(p.predict("manana"), "mañana") ||
               has_word(p.predict("manan"), "mañana"),
           "US typing 'manan' finds 'mañana'");
    EXPECT(has_word(p.predict("tambie"), "también"), "US typing 'tambie' finds 'también'");
    EXPECT(has_word(p.predict("informac"), "información"), "US typing 'informac' finds 'información'");
    EXPECT(has_word(p.predict("espan"), "español"), "US typing 'espan' finds 'español'");

    // Spanish next-word bigrams.
    p.on_sentence_boundary();
    p.on_word_accepted("buenos");
    EXPECT(has_word(p.predict_next_word(), "días"), "'buenos ' suggests 'días'");

    p.on_sentence_boundary();
    p.on_word_accepted("muchas");
    EXPECT(has_word(p.predict_next_word(), "gracias"), "'muchas ' suggests 'gracias'");

    // Spanish phrase completion.
    p.on_sentence_boundary();
    p.on_word_accepted("nos");
    p.on_word_accepted("vemos");
    EXPECT(has_word(p.predict_next_word(), "mañana"), "'nos vemos ' suggests 'mañana'");

    // Seamless switch back to English without toggling IMs.
    p.on_sentence_boundary();
    EXPECT(has_word(p.predict("resch"), "reschedule") ||
               has_word(p.predict("resch"), "Reschedule"),
           "English 'resch' still completes smoothly alongside Spanish");
}

} // namespace

int main() {
    signal(SIGPIPE, SIG_IGN);
    test_phase3_generative_mode();
    test_phase4_bilingual_en_es();
    if (failures != 0) {
        std::cerr << "Phase 3/4 regression failures: " << failures << '\n';
        return 1;
    }
    std::cout << "Phase 3/4 regression checks passed.\n";
    return 0;
}
