#include "predictor/ai_reranker.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;
#define EXPECT(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL line " << __LINE__ << ": " << (msg) << '\n';    \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

class MockHttpServer {
public:
    explicit MockHttpServer(bool use_unix_socket = false) : is_unix_(use_unix_socket) {
        if (is_unix_) {
            std::string pattern = "/tmp/sc-mock-sock-XXXXXX";
            std::vector<char> buf(pattern.begin(), pattern.end());
            buf.push_back('\0');
            int fd = mkstemp(buf.data());
            if (fd >= 0) close(fd);
            socket_path_ = buf.data();
            std::filesystem::remove(socket_path_);

            listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);
            bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            listen(listen_fd_, 8);
        } else {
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
        }
        server_thread_ = std::thread([this]() { run(); });
    }

    ~MockHttpServer() {
        stop_.store(true);
        if (listen_fd_ >= 0) {
            shutdown(listen_fd_, SHUT_RDWR);
            close(listen_fd_);
            listen_fd_ = -1;
        }
        if (server_thread_.joinable()) server_thread_.join();
        if (!socket_path_.empty()) std::filesystem::remove(socket_path_);
    }

    std::string api_base() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/v1";
    }
    const std::string& socket_path() const { return socket_path_; }

    void set_delay_ms(int ms) { delay_ms_.store(ms); }
    void set_close_without_reply(bool v) { close_without_reply_.store(v); }
    void set_ranking_json(std::string ranking_content) {
        std::lock_guard<std::mutex> lock(mu_);
        ranking_content_ = std::move(ranking_content);
    }

    int request_count() const { return request_count_.load(); }
    int accepted_connections() const { return accepted_connections_.load(); }
    std::vector<std::string> recorded_bodies() const {
        std::lock_guard<std::mutex> lock(mu_);
        return bodies_;
    }

private:
    bool is_unix_ = false;
    int listen_fd_ = -1;
    int port_ = 0;
    std::string socket_path_;
    std::atomic<bool> stop_{false};
    std::atomic<int> delay_ms_{0};
    std::atomic<bool> close_without_reply_{false};
    std::atomic<int> request_count_{0};
    std::atomic<int> accepted_connections_{0};
    mutable std::mutex mu_;
    std::string ranking_content_ = R"({"ranking":["beta","alpha","gamma"]})";
    std::vector<std::string> bodies_;
    std::thread server_thread_;

    bool read_one_request(int client_fd, std::string& leftover, std::string& body_out) {
        while (!stop_.load()) {
            const auto header_end = leftover.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                const std::string headers = leftover.substr(0, header_end);
                std::size_t content_len = 0;
                std::string lower = headers;
                for (auto& c : lower) {
                    if (c >= 'A' && c <= 'Z') c += 32;
                }
                const auto cl_pos = lower.find("content-length:");
                if (cl_pos != std::string::npos) {
                    const auto line_end = lower.find("\r\n", cl_pos);
                    const std::string val = lower.substr(cl_pos + 15, line_end - (cl_pos + 15));
                    content_len = static_cast<std::size_t>(std::stoul(val));
                }
                const std::size_t total_needed = header_end + 4 + content_len;
                if (leftover.size() >= total_needed) {
                    body_out = leftover.substr(header_end + 4, content_len);
                    leftover.erase(0, total_needed);
                    return true;
                }
            }

            pollfd pfd{client_fd, POLLIN, 0};
            const int rc = poll(&pfd, 1, 20);
            if (rc < 0) return false;
            if (rc == 0) continue;
            char buf[4096];
            const ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
            if (n <= 0) return false;
            leftover.append(buf, static_cast<std::size_t>(n));
        }
        return false;
    }

    void handle_client(int client_fd) {
        std::string leftover;
        while (!stop_.load()) {
            std::string body;
            if (!read_one_request(client_fd, leftover, body)) break;

            request_count_.fetch_add(1);
            std::string ranking;
            {
                std::lock_guard<std::mutex> lock(mu_);
                bodies_.push_back(std::move(body));
                ranking = ranking_content_;
            }

            if (close_without_reply_.load()) {
                break;
            }

            int remaining = delay_ms_.load();
            while (remaining > 0 && !stop_.load()) {
                const int slice = std::min(remaining, 5);
                std::this_thread::sleep_for(std::chrono::milliseconds(slice));
                remaining -= slice;
            }
            if (stop_.load()) break;

            nlohmann::json resp = {
                {"choices", nlohmann::json::array({
                    {{"message", {{"content", ranking}}}}
                })}
            };
            const std::string resp_body = resp.dump();
            const std::string http_resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Connection: keep-alive\r\n"
                "Content-Length: " + std::to_string(resp_body.size()) + "\r\n\r\n" +
                resp_body;

            std::size_t sent = 0;
            while (sent < http_resp.size()) {
                const ssize_t n = send(client_fd, http_resp.data() + sent,
                                       http_resp.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) return;
                sent += static_cast<std::size_t>(n);
            }
        }
    }

    void run() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            const int rc = poll(&pfd, 1, 20);
            if (rc <= 0) continue;
            const int client_fd = accept(listen_fd_, nullptr, nullptr);
            if (client_fd < 0) continue;
            accepted_connections_.fetch_add(1);
            handle_client(client_fd);
            close(client_fd);
        }
    }
};

bool wait_until(const std::function<bool()>& pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

void test_local_endpoint_no_key_and_keep_alive() {
    unsetenv("OPENAI_API_KEY");
    MockHttpServer server(false);

    linuxcomplete::AiRerankerConfig cfg;
    cfg.enabled = true;
    cfg.smart_fallback = false;
    cfg.model = "local-test";
    cfg.timeout_ms = 1000;
    cfg.api_base = server.api_base();
    cfg.debounce_ms = 0;

    linuxcomplete::AsyncAiReranker reranker(cfg);
    EXPECT(reranker.is_enabled(), "local loopback endpoint enabled without API key");

    std::atomic<int> done_count{0};
    std::mutex res_mu;
    std::string top_word;

    const std::vector<linuxcomplete::Candidate> c1 = {
        {"alpha", 100}, {"beta", 90}, {"gamma", 80}
    };
    reranker.submit(1, c1, {"", "one", "two", false, true, "hello one two "},
                    [&](uint64_t gen, std::vector<linuxcomplete::Candidate> ranked) {
                        std::lock_guard<std::mutex> lock(res_mu);
                        if (gen == 1 && !ranked.empty()) top_word = ranked[0].word;
                        done_count.fetch_add(1);
                    });
    EXPECT(wait_until([&]() { return done_count.load() == 1; }, 1000), "first local request completed");
    EXPECT(top_word == "beta", "reranked top candidate applied");

    server.set_ranking_json(R"({"ranking":["gamma","alpha","beta"]})");
    const std::vector<linuxcomplete::Candidate> c2 = {
        {"alpha", 101}, {"beta", 91}, {"gamma", 81}
    };
    reranker.submit(2, c2, {"", "three", "four", false, true, "next three four "},
                    [&](uint64_t gen, std::vector<linuxcomplete::Candidate> ranked) {
                        std::lock_guard<std::mutex> lock(res_mu);
                        if (gen == 2 && !ranked.empty()) top_word = ranked[0].word;
                        done_count.fetch_add(1);
                    });
    EXPECT(wait_until([&]() { return done_count.load() == 2; }, 1000), "second local request completed");
    EXPECT(top_word == "gamma", "second reranked top candidate applied");

    EXPECT(server.request_count() == 2, "server received both requests");
    EXPECT(server.accepted_connections() == 1, "HTTP/1.1 keep-alive reused a single TCP connection");

    const auto bodies = server.recorded_bodies();
    EXPECT(bodies.size() == 2, "captured both request bodies");
    if (!bodies.empty()) {
        EXPECT(bodies[0].find("hello one two ") != std::string::npos,
               "request prompt includes rolling context_text");
    }
}

void test_unix_socket_transport() {
    unsetenv("OPENAI_API_KEY");
    MockHttpServer server(true);
    server.set_ranking_json(R"({"ranking":["gamma","beta","alpha"]})");

    linuxcomplete::AiRerankerConfig cfg;
    cfg.enabled = true;
    cfg.smart_fallback = false;
    cfg.model = "local-unix";
    cfg.timeout_ms = 1000;
    cfg.unix_socket_path = server.socket_path();
    cfg.debounce_ms = 0;

    linuxcomplete::AsyncAiReranker reranker(cfg);
    EXPECT(reranker.is_enabled(), "unix socket endpoint enabled without API key");

    std::atomic<bool> done{false};
    std::string top;
    reranker.submit(1, {{"alpha", 100}, {"beta", 95}, {"gamma", 90}},
                    {"u", "ctx", "word", false, false, "unix ctx word u"},
                    [&](uint64_t, std::vector<linuxcomplete::Candidate> ranked) {
                        if (!ranked.empty()) top = ranked[0].word;
                        done.store(true);
                    });
    EXPECT(wait_until([&]() { return done.load(); }, 1000), "unix socket request completed");
    EXPECT(top == "gamma", "unix socket rerank applied");
    EXPECT(server.request_count() == 1, "unix socket server handled 1 request");
}

void test_debounce_coalescing() {
    MockHttpServer server(false);

    linuxcomplete::AiRerankerConfig cfg;
    cfg.enabled = true;
    cfg.smart_fallback = false;
    cfg.model = "debounce-test";
    cfg.timeout_ms = 1000;
    cfg.api_base = server.api_base();
    cfg.debounce_ms = 60;

    linuxcomplete::AsyncAiReranker reranker(cfg);
    std::atomic<int> callbacks{0};
    std::atomic<uint64_t> last_gen{0};

    for (uint64_t g = 1; g <= 5; ++g) {
        reranker.submit(g, {{"alpha", 100 + static_cast<int>(g)}, {"beta", 90}},
                        {"p", "a", "b", false, false, "debounce " + std::to_string(g)},
                        [&](uint64_t gen, std::vector<linuxcomplete::Candidate>) {
                            last_gen.store(gen);
                            callbacks.fetch_add(1);
                        });
        if (g < 5) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    EXPECT(wait_until([&]() { return callbacks.load() >= 1; }, 1000),
           "debounced final generation completed");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT(callbacks.load() == 1, "only one callback fired for 5 rapid submissions");
    EXPECT(last_gen.load() == 5, "callback corresponds to generation 5");
    EXPECT(server.request_count() == 1, "server received exactly 1 coalesced HTTP request");
}

void test_non_blocking_submit_and_disconnect() {
    MockHttpServer server(false);
    server.set_delay_ms(400);

    linuxcomplete::AiRerankerConfig cfg;
    cfg.enabled = true;
    cfg.smart_fallback = false;
    cfg.model = "nonblock-test";
    cfg.timeout_ms = 1000;
    cfg.api_base = server.api_base();
    cfg.debounce_ms = 0;

    linuxcomplete::AsyncAiReranker reranker(cfg);
    const auto t0 = std::chrono::steady_clock::now();
    reranker.submit(1, {{"alpha", 100}, {"beta", 90}},
                    {"", "slow", "req", false, true, "slow req "},
                    [](uint64_t, std::vector<linuxcomplete::Candidate>) {});
    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT(elapsed_us < 5000, "submit() returned in < 5ms while server sleeps 400ms");

    // Also verify abrupt disconnect does not block or crash.
    server.set_delay_ms(0);
    server.set_close_without_reply(true);
    const auto t1 = std::chrono::steady_clock::now();
    reranker.submit(2, {{"alpha", 102}, {"beta", 90}},
                    {"", "drop", "req", false, true, "drop req "},
                    [](uint64_t, std::vector<linuxcomplete::Candidate>) {});
    const auto elapsed2_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t1).count();
    EXPECT(elapsed2_us < 5000, "submit() returned in < 5ms on disconnecting server");
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
}

void test_stale_reply_cancellation() {
    MockHttpServer server(false);
    server.set_delay_ms(300);

    linuxcomplete::AiRerankerConfig cfg;
    cfg.enabled = true;
    cfg.smart_fallback = false;
    cfg.model = "cancel-test";
    cfg.timeout_ms = 1500;
    cfg.api_base = server.api_base();
    cfg.debounce_ms = 0;

    linuxcomplete::AsyncAiReranker reranker(cfg);
    std::atomic<bool> gen1_called{false};
    std::atomic<bool> gen2_called{false};

    reranker.submit(1, {{"alpha", 110}, {"beta", 90}},
                    {"", "stale", "one", false, true, "stale one "},
                    [&](uint64_t gen, std::vector<linuxcomplete::Candidate>) {
                        if (gen == 1) gen1_called.store(true);
                    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    server.set_delay_ms(0);
    reranker.cancel(2);
    reranker.submit(3, {{"alpha", 111}, {"beta", 91}},
                    {"", "fresh", "three", false, true, "fresh three "},
                    [&](uint64_t gen, std::vector<linuxcomplete::Candidate>) {
                        if (gen == 3) gen2_called.store(true);
                    });

    EXPECT(wait_until([&]() { return gen2_called.load(); }, 1000),
           "fresh generation 3 completed after cancelling slow generation 1");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT(!gen1_called.load(), "stale generation 1 callback was never invoked");
}

void test_fast_destructor_aborts_inflight() {
    MockHttpServer server(false);
    server.set_delay_ms(2000);

    linuxcomplete::AiRerankerConfig cfg;
    cfg.enabled = true;
    cfg.smart_fallback = false;
    cfg.model = "dtor-test";
    cfg.timeout_ms = 5000;
    cfg.api_base = server.api_base();
    cfg.debounce_ms = 0;

    auto start = std::chrono::steady_clock::now();
    {
        linuxcomplete::AsyncAiReranker reranker(cfg);
        reranker.submit(1, {{"alpha", 120}, {"beta", 90}},
                        {"", "hang", "test", false, true, "hang test "},
                        [](uint64_t, std::vector<linuxcomplete::Candidate>) {});
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        start = std::chrono::steady_clock::now();
    }
    const auto dtor_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    EXPECT(dtor_ms < 1200, "destructor aborted in-flight request promptly instead of waiting timeout_ms");
}

} // namespace

int main() {
    signal(SIGPIPE, SIG_IGN);
    test_local_endpoint_no_key_and_keep_alive();
    test_unix_socket_transport();
    test_debounce_coalescing();
    test_non_blocking_submit_and_disconnect();
    test_stale_reply_cancellation();
    test_fast_destructor_aborts_inflight();
    if (failures != 0) {
        std::cerr << "AsyncAiReranker tests failed: " << failures << '\n';
        return 1;
    }
    std::cout << "AsyncAiReranker tests passed.\n";
    return 0;
}
