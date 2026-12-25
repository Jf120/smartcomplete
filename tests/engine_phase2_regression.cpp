#include "engine/engine.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;
#define EXPECT(x)                                                              \
    do {                                                                       \
        if (!(x)) {                                                            \
            std::cerr << "FAIL line " << __LINE__ << ": " #x "\n";             \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

class Client : public fcitx::InputContext {
public:
    explicit Client(fcitx::InputContextManager& manager,
                    const std::string& program = "test-editor")
        : InputContext(manager, program) {
        created();
    }
    ~Client() override { destroy(); }
    const char* frontend() const override { return "test"; }
    std::string committed;
    std::string displayed_preedit;

private:
    void commitStringImpl(const std::string& text) override { committed += text; }
    void deleteSurroundingTextImpl(int, unsigned int) override {}
    void forwardKeyImpl(const fcitx::ForwardKeyEvent&) override {}
    void updatePreeditImpl() override {
        displayed_preedit = inputPanel().clientPreedit().toString();
    }
};

struct IsolatedHome {
    std::string previous = std::getenv("HOME") ? std::getenv("HOME") : "";
    bool had_home = std::getenv("HOME") != nullptr;
    std::filesystem::path path;

    explicit IsolatedHome(const std::string& extra_conf_json = R"({"max_candidates":8,"min_prefix_length":2,"min_candidate_score":0,"complete_word_extension_min_score":0,"ai_rerank_enabled":false})") {
        auto pattern = (std::filesystem::temp_directory_path() / "smartcomplete-phase2-XXXXXX").string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        auto* result = mkdtemp(name.data());
        if (!result) throw std::runtime_error("mkdtemp failed");
        path = result;
        setenv("HOME", result, 1);

        auto dict = path / ".local/share/linuxcomplete/dict";
        std::filesystem::create_directories(dict);
        std::ofstream(dict / "en_US.txt")
            << "hello\nhelp\nhelmet\nhelper\nhelpful\nam\nare\n";
        auto frequency = dict.parent_path() / "frequency";
        std::filesystem::create_directories(frequency);
        std::ofstream(frequency / "en_freq.txt")
            << "hello 1000\nhelp 1000\nhelmet 1000\nhelper 1000\nhelpful 1000\nam 900\nare 900\n";
        auto ngram = dict.parent_path() / "ngram";
        std::filesystem::create_directories(ngram);
        std::ofstream(ngram / "en_bigrams.txt")
            << "hello help 100\nhello helmet 90\nhello helper 80\nhello helpful 70\n";
        auto config = path / ".config/linuxcomplete";
        std::filesystem::create_directories(config);
        std::ofstream(config / "linuxcomplete.conf") << extra_conf_json;

        unsetenv("OPENAI_API_KEY");
        unsetenv("LINUXCOMPLETE_AI_ENABLED");
        unsetenv("LINUXCOMPLETE_AI_API_BASE");
        unsetenv("LINUXCOMPLETE_AI_DEBOUNCE_MS");
    }

    ~IsolatedHome() {
        if (had_home) setenv("HOME", previous.c_str(), 1);
        else unsetenv("HOME");
        std::filesystem::remove_all(path);
    }
};

class LocalMockServer {
public:
    explicit LocalMockServer(int delay_ms, std::string ranking_json)
        : delay_ms_(delay_ms), ranking_json_(std::move(ranking_json)) {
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

    ~LocalMockServer() {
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

private:
    int listen_fd_ = -1;
    int port_ = 0;
    int delay_ms_ = 0;
    std::string ranking_json_;
    std::atomic<bool> stop_{false};
    std::atomic<int> request_count_{0};
    std::thread thread_;

    void run() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            if (poll(&pfd, 1, 20) <= 0) continue;
            int fd = accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) continue;
            std::string leftover;
            while (!stop_.load()) {
                bool got = false;
                while (!stop_.load()) {
                    const auto he = leftover.find("\r\n\r\n");
                    if (he != std::string::npos) {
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
                    char buf[4096];
                    if (cpfd.revents & POLLIN) {
                        const ssize_t n = recv(fd, buf, sizeof(buf), 0);
                        if (n <= 0) goto done_client;
                        leftover.append(buf, static_cast<std::size_t>(n));
                    }
                }
                if (!got) break;
                request_count_.fetch_add(1);
                int rem = delay_ms_;
                while (rem > 0 && !stop_.load()) {
                    const int s = std::min(rem, 5);
                    std::this_thread::sleep_for(std::chrono::milliseconds(s));
                    rem -= s;
                }
                if (stop_.load()) break;
                nlohmann::json resp = {
                    {"choices", nlohmann::json::array({
                        {{"message", {{"content", ranking_json_}}}}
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

void send(linuxcomplete::LinuxCompleteEngine& engine, Client& client, const fcitx::Key& key) {
    fcitx::InputMethodEntry entry("linuxcomplete", "SmartComplete", "en", "linuxcomplete");
    fcitx::KeyEvent event(&client, key, false);
    engine.keyEvent(entry, event);
}

void type_word(linuxcomplete::LinuxCompleteEngine& engine, Client& client, const std::string& w) {
    for (char ch : w) send(engine, client, fcitx::Key(static_cast<fcitx::KeySym>(ch)));
}

void test_context_tracking_and_cap() {
    IsolatedHome home;
    fcitx::InputContextManager manager;
    Client client(manager);
    client.setCapabilityFlags(fcitx::CapabilityFlag::SurroundingText);
    client.surroundingText().setText("i ", 2, 2);
    linuxcomplete::LinuxCompleteEngine engine(nullptr);

    // Space contraction merge: "i " + "am" + Space -> "I'm "
    type_word(engine, client, "i");
    send(engine, client, fcitx::Key(FcitxKey_space));
    EXPECT(engine.context_text() == "i ");
    client.surroundingText().setText("i ", 2, 2);
    type_word(engine, client, "am");
    send(engine, client, fcitx::Key(FcitxKey_space));
    EXPECT(engine.context_text() == "I'm ");

    // Tab accept + punctuation preserves multi-sentence context
    type_word(engine, client, "he");
    auto list = client.inputPanel().candidateList();
    EXPECT(list != nullptr);
    std::string accepted = list ? list->candidate(0).text().toString() : "";
    send(engine, client, fcitx::Key(FcitxKey_Tab));
    EXPECT(engine.context_text() == "I'm " + accepted);

    send(engine, client, fcitx::Key(FcitxKey_comma));
    send(engine, client, fcitx::Key(FcitxKey_space));
    // Dismiss next-word suggestions so period appends literal punctuation.
    send(engine, client, fcitx::Key(FcitxKey_Escape));
    send(engine, client, fcitx::Key(FcitxKey_period));
    EXPECT(engine.context_text() == "I'm " + accepted + ", .");

    // Empty-buffer backspace pops 1 char from rolling context
    send(engine, client, fcitx::Key(FcitxKey_BackSpace));
    EXPECT(engine.context_text() == "I'm " + accepted + ", ");

    // Rolling ~150-char cap
    for (int i = 0; i < 35; ++i) {
        type_word(engine, client, "hello");
        send(engine, client, fcitx::Key(FcitxKey_space));
    }
    EXPECT(engine.context_text().size() <= 150);
    EXPECT(engine.context_text().find("hello ") != std::string::npos);
}

void test_context_resets() {
    IsolatedHome home;
    fcitx::InputContextManager manager;
    Client client_a(manager);
    Client client_b(manager);
    linuxcomplete::LinuxCompleteEngine engine(nullptr);
    fcitx::InputMethodEntry entry("linuxcomplete", "SmartComplete", "en", "linuxcomplete");

    auto seed = [&](Client& c) {
        type_word(engine, c, "hello");
        send(engine, c, fcitx::Key(FcitxKey_space));
        EXPECT(engine.context_text() == "hello ");
    };

    // Focus change between two Client instances
    seed(client_a);
    type_word(engine, client_b, "ok");
    EXPECT(engine.context_text().empty());
    // Escape commits literal "ok" instead of deleting it.
    send(engine, client_b, fcitx::Key(FcitxKey_Escape));
    EXPECT(engine.context_text() == "ok");
    send(engine, client_b, fcitx::Key(FcitxKey_Return));
    EXPECT(engine.context_text().empty());

    // Password field
    seed(client_b);
    client_b.setCapabilityFlags(fcitx::CapabilityFlag::Password);
    send(engine, client_b, fcitx::Key(FcitxKey_s));
    EXPECT(engine.context_text().empty());
    client_b.setCapabilityFlags(fcitx::CapabilityFlag::NoFlag);

    // Sensitive field: still shows Tier 1 suggestions, but never retains context.
    seed(client_b);
    client_b.setCapabilityFlags(fcitx::CapabilityFlag::Sensitive);
    type_word(engine, client_b, "he");
    EXPECT(engine.context_text().empty());
    EXPECT(client_b.inputPanel().candidateList() != nullptr);
    send(engine, client_b, fcitx::Key(FcitxKey_Escape));
    client_b.setCapabilityFlags(fcitx::CapabilityFlag::NoFlag);

    // Super+A: flushes buffer, resets context, and passes through without inserting 'a'.
    seed(client_b);
    send(engine, client_b, fcitx::Key(FcitxKey_a, fcitx::KeyState::Super));
    EXPECT(engine.context_text().empty());
    EXPECT(client_b.inputPanel().clientPreedit().toString().empty());

    // URL field
    seed(client_b);
    client_b.setCapabilityFlags(fcitx::CapabilityFlag::Url);
    send(engine, client_b, fcitx::Key(FcitxKey_s));
    EXPECT(engine.context_text().empty());
    client_b.setCapabilityFlags(fcitx::CapabilityFlag::NoFlag);

    // Enter
    seed(client_b);
    send(engine, client_b, fcitx::Key(FcitxKey_Return));
    EXPECT(engine.context_text().empty());

    // Cursor jumps (Home, End, Left, Right with no popup)
    for (auto key : {FcitxKey_Home, FcitxKey_End, FcitxKey_Left, FcitxKey_Right}) {
        seed(client_b);
        send(engine, client_b, fcitx::Key(FcitxKey_Escape));
        send(engine, client_b, fcitx::Key(key));
        EXPECT(engine.context_text().empty());
    }

    // Ctrl+A
    seed(client_b);
    send(engine, client_b, fcitx::Key(FcitxKey_a, fcitx::KeyState::Ctrl));
    EXPECT(engine.context_text().empty());

    // activate / deactivate / reset
    seed(client_b);
    {
        fcitx::InputContextEvent ev(&client_b, fcitx::EventType::InputContextFocusOut);
        engine.deactivate(entry, ev);
    }
    EXPECT(engine.context_text().empty());

    seed(client_b);
    {
        fcitx::InputContextEvent ev(&client_b, fcitx::EventType::InputContextFocusIn);
        engine.activate(entry, ev);
    }
    EXPECT(engine.context_text().empty());

    seed(client_b);
    {
        fcitx::InputContextEvent ev(&client_b, fcitx::EventType::InputContextReset);
        engine.reset(entry, ev);
    }
    EXPECT(engine.context_text().empty());
}

void test_async_ui_refresh_and_stale_drop() {
    LocalMockServer server(80, R"({"ranking":["helpful","helmet","helper"]})");
    const std::string conf =
        std::string(R"({"max_candidates":8,"min_prefix_length":2,"min_candidate_score":0,)") +
        R"("complete_word_extension_min_score":0,"ai_rerank_enabled":true,)" +
        R"("ai_smart_fallback":false,"ai_debounce_ms":15,"ai_timeout_ms":500,)" +
        R"("ai_api_base":")" + server.api_base() + R"("})";
    IsolatedHome home(conf);

    fcitx::InputContextManager manager;
    Client client(manager);
    linuxcomplete::LinuxCompleteEngine engine(nullptr);

    std::mutex q_mu;
    std::queue<std::function<void()>> ui_queue;
    engine.set_main_loop_dispatcher_for_test([&](std::function<void()> task) {
        std::lock_guard<std::mutex> lock(q_mu);
        ui_queue.push(std::move(task));
    });

    auto wait_for_task = [&](int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lock(q_mu);
                if (!ui_queue.empty()) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };

    auto drain_ui = [&]() {
        while (true) {
            std::function<void()> task;
            {
                std::lock_guard<std::mutex> lock(q_mu);
                if (ui_queue.empty()) break;
                task = std::move(ui_queue.front());
                ui_queue.pop();
            }
            task();
        }
    };

    // Keystroke returns in < 5 ms even while mock server delays 80 ms.
    send(engine, client, fcitx::Key(FcitxKey_h));
    const auto t0 = std::chrono::steady_clock::now();
    send(engine, client, fcitx::Key(FcitxKey_e));
    const auto key_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT(key_us < 5000);

    auto initial_list = client.inputPanel().candidateList();
    EXPECT(initial_list != nullptr);
    const std::string initial_top = initial_list ? initial_list->candidate(0).text().toString() : "";
    EXPECT(initial_top != "helpful" && initial_top != "Helpful");

    // Draining while generation matches applies the AI-reranked order.
    EXPECT(wait_for_task(1000));
    drain_ui();
    auto updated_list = client.inputPanel().candidateList();
    EXPECT(updated_list != nullptr);
    if (updated_list) {
        const std::string new_top = updated_list->candidate(0).text().toString();
        EXPECT(new_top == "helpful" || new_top == "Helpful");
    }

    // Pressing Down arrow before draining drops a stale reply without altering popup.
    send(engine, client, fcitx::Key(FcitxKey_l));
    EXPECT(wait_for_task(1000));
    const auto before_list = client.inputPanel().candidateList();
    const std::string before_top = before_list ? before_list->candidate(0).text().toString() : "";
    send(engine, client, fcitx::Key(FcitxKey_Down));
    const int cursor_after_down = client.inputPanel().candidateList()->cursorIndex();
    drain_ui();
    const auto after_list = client.inputPanel().candidateList();
    EXPECT(after_list != nullptr);
    if (after_list) {
        EXPECT(after_list->candidate(0).text().toString() == before_top);
        EXPECT(after_list->cursorIndex() == cursor_after_down);
    }
}

void test_xcompose_accents_and_privacy() {
    const std::string conf =
        R"({"max_candidates":8,"min_prefix_length":2,"min_candidate_score":0,)"
        R"("complete_word_extension_min_score":0,"ai_rerank_enabled":false,)"
        R"("disabled_programs_extend":["ghostty"]})";
    IsolatedHome home(conf);
    fcitx::InputContextManager manager;
    Client client(manager);
    linuxcomplete::LinuxCompleteEngine engine(nullptr);

    // Minimal stateful fake XCompose table matching Omarchy's Shift+CapsLock behavior.
    std::vector<fcitx::KeySym> seq;
    auto reset_seq = [&](fcitx::InputContext*) { seq.clear(); };
    auto is_comp = [&](fcitx::InputContext*) { return !seq.empty(); };
    auto process_comp = [&](fcitx::InputContext*, fcitx::KeySym sym) -> std::optional<std::string> {
        if (seq.empty()) {
            if (sym == FcitxKey_Multi_key) {
                seq.push_back(sym);
                return std::string{};
            }
            return std::nullopt;
        }
        seq.push_back(sym);
        if (seq.size() == 2) {
            if (sym == FcitxKey_apostrophe || sym == FcitxKey_asciitilde || sym == FcitxKey_space) {
                return std::string{};
            }
            return std::nullopt;
        }
        if (seq.size() == 3) {
            const auto mod = seq[1];
            seq.clear();
            if (mod == FcitxKey_apostrophe && sym == FcitxKey_a) return std::string("á");
            if (mod == FcitxKey_apostrophe && sym == FcitxKey_e) return std::string("é");
            if (mod == FcitxKey_asciitilde && sym == FcitxKey_n) return std::string("ñ");
            if (mod == FcitxKey_space && sym == FcitxKey_n) return std::string("Test User");
            return std::nullopt;
        }
        seq.clear();
        return std::nullopt;
    };

    engine.set_compose_hooks_for_test({is_comp, process_comp, reset_seq});

    // 1. Mid-word accent: "caf" + Multi_key + ' + e -> "café"
    type_word(engine, client, "caf");
    send(engine, client, fcitx::Key(FcitxKey_Multi_key));
    send(engine, client, fcitx::Key(FcitxKey_apostrophe));
    send(engine, client, fcitx::Key(FcitxKey_e));
    EXPECT(client.committed == "café");
    EXPECT(engine.context_text() == "café");

    // 2. Modifier mid-sequence (Shift_L before '~') must not break compose.
    send(engine, client, fcitx::Key(FcitxKey_Multi_key));
    send(engine, client, fcitx::Key(FcitxKey_Shift_L));
    send(engine, client, fcitx::Key(FcitxKey_asciitilde, fcitx::KeyState::Shift));
    send(engine, client, fcitx::Key(FcitxKey_n));
    EXPECT(client.committed == "caféñ");
    EXPECT(engine.context_text() == "caféñ");

    // 3. Multi-word macro: Multi_key + Space + n -> "Test User"
    send(engine, client, fcitx::Key(FcitxKey_Multi_key));
    send(engine, client, fcitx::Key(FcitxKey_space));
    send(engine, client, fcitx::Key(FcitxKey_n));
    EXPECT(client.committed == "caféñTest User");
    EXPECT(engine.context_text() == "caféñTest User");

    // 4. Invalid sequence: Multi_key + z is consumed cleanly, next letter types normally.
    send(engine, client, fcitx::Key(FcitxKey_Multi_key));
    send(engine, client, fcitx::Key(FcitxKey_z));
    EXPECT(seq.empty());
    type_word(engine, client, "ok");
    send(engine, client, fcitx::Key(FcitxKey_space));
    EXPECT(client.committed == "caféñTest Userok ");

    // 5. Password field & disabled program: compose commits to client without leaking into context.
    Client pw_client(manager);
    pw_client.setCapabilityFlags(fcitx::CapabilityFlag::Password);
    send(engine, pw_client, fcitx::Key(FcitxKey_Multi_key));
    send(engine, pw_client, fcitx::Key(FcitxKey_apostrophe));
    send(engine, pw_client, fcitx::Key(FcitxKey_a));
    EXPECT(pw_client.committed == "á");
    EXPECT(engine.context_text().empty());

    Client term_client(manager, "ghostty");
    send(engine, term_client, fcitx::Key(FcitxKey_Multi_key));
    send(engine, term_client, fcitx::Key(FcitxKey_apostrophe));
    send(engine, term_client, fcitx::Key(FcitxKey_a));
    EXPECT(term_client.committed == "á");
    EXPECT(engine.context_text().empty());
}

} // namespace

int main() {
    signal(SIGPIPE, SIG_IGN);
    test_context_tracking_and_cap();
    test_context_resets();
    test_async_ui_refresh_and_stale_drop();
    test_xcompose_accents_and_privacy();
    std::cout << "Engine Phase 2 regression failures: " << failures << '\n';
    return failures ? 1 : 0;
}
