#include "engine/engine.h"
#include "predictor/corpus_collector.h"

#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <sys/stat.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <string>
#include <unistd.h>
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

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        auto pattern = (std::filesystem::temp_directory_path() / "smartcomplete-corpus-XXXXXX").string();
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        char* created = mkdtemp(buf.data());
        if (!created) throw std::runtime_error("mkdtemp failed");
        path = created;
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct IsolatedHome {
    std::string previous = std::getenv("HOME") ? std::getenv("HOME") : "";
    bool had_home = std::getenv("HOME") != nullptr;
    std::filesystem::path path;

    explicit IsolatedHome(bool enable_collection) {
        auto pattern = (std::filesystem::temp_directory_path() / "smartcomplete-5c-home-XXXXXX").string();
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        char* created = mkdtemp(buf.data());
        if (!created) throw std::runtime_error("mkdtemp failed");
        path = created;
        std::filesystem::create_directories(path / ".config" / "linuxcomplete");
        std::ofstream conf(path / ".config" / "linuxcomplete" / "linuxcomplete.conf");
        conf << R"({"languages":["en","es"],"ai_rerank_enabled":false,"auto_correct_enabled":false,"collect_training_data":)"
             << (enable_collection ? "true" : "false") << "}";
        setenv("HOME", path.c_str(), 1);
    }

    ~IsolatedHome() {
        if (had_home) setenv("HOME", previous.c_str(), 1);
        else unsetenv("HOME");
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

class Client : public fcitx::InputContext {
public:
    explicit Client(fcitx::InputContextManager& manager, const std::string& program = "test-editor")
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
    void updatePreeditImpl() override { displayed_preedit = inputPanel().clientPreedit().toString(); }
};

void send_text(linuxcomplete::LinuxCompleteEngine& engine, Client& client, const std::string& text) {
    fcitx::InputMethodEntry entry("linuxcomplete", "SmartComplete", "*", "linuxcomplete");
    for (unsigned char ch : text) {
        fcitx::KeySym sym = (ch == ' ') ? FcitxKey_space : (ch == '.' ? FcitxKey_period : static_cast<fcitx::KeySym>(ch));
        fcitx::KeyEvent ev(&client, fcitx::Key(sym), false);
        engine.keyEvent(entry, ev);
    }
}

void test_scrub_and_validate() {
    using linuxcomplete::CorpusCollector;
    // Clean EN & ES sentences pass.
    EXPECT(CorpusCollector::scrub_and_validate("I will see you tomorrow morning.").has_value());
    EXPECT(CorpusCollector::scrub_and_validate("Muchas gracias por tu tiempo y ayuda.").has_value());

    // Short fragments rejected.
    EXPECT(!CorpusCollector::scrub_and_validate("too short").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("one two three").has_value());

    // Emails, URLs, file paths, secret prefixes, long tokens, and 4+ digit runs rejected.
    EXPECT(!CorpusCollector::scrub_and_validate("Reach me at user@example.com tomorrow.").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("Check https://example.com/docs for details.").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("Look inside /home/demo/notes/private.txt please.").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("Here is my key sk-1234567890abcdefghij.").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("Token abcdefgh12345678abcdefgh12345678 pasted here.").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("My verification code is 482910 right now.").has_value());
    EXPECT(!CorpusCollector::scrub_and_validate("Line with\nnewline inside should fail.").has_value());
}

void test_record_permissions_and_dedup() {
    TempDir tmp;
    const auto out = tmp.path / "training" / "corpus.jsonl";

    // Disabled by default -> writes nothing.
    linuxcomplete::CorpusCollector disabled(false, out.string());
    EXPECT(!disabled.record("This sentence should never be written anywhere."));
    EXPECT(!std::filesystem::exists(out));

    // Enabled -> creates 0700 dir and 0600 file, deduplicates consecutive lines.
    linuxcomplete::CorpusCollector collector(true, out.string(), 2);
    EXPECT(collector.record("Looking forward to working on this project."));
    EXPECT(!collector.record("Looking forward to working on this project."));
    EXPECT(collector.record("Nos vemos mañana temprano en la oficina."));
    // max_lines = 2 cap enforced.
    EXPECT(!collector.record("This third sentence exceeds the configured cap."));

    struct stat dst{};
    EXPECT(::stat(out.parent_path().c_str(), &dst) == 0);
    EXPECT((dst.st_mode & 0777) == 0700);
    struct stat fst{};
    EXPECT(::stat(out.c_str(), &fst) == 0);
    EXPECT((fst.st_mode & 0777) == 0600);

    std::ifstream in(out);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    EXPECT(lines.size() == 2);
    auto j0 = nlohmann::json::parse(lines[0]);
    EXPECT(j0["text"] == "Looking forward to working on this project.");
}

void test_engine_respects_sensitive_and_password() {
    IsolatedHome home(true);
    fcitx::InputContextManager manager;
    Client client(manager);
    linuxcomplete::LinuxCompleteEngine engine(nullptr);
    EXPECT(engine.is_corpus_collection_enabled());

    // Normal field records sentence on period.
    send_text(engine, client, "This is a clean normal test sentence.");

    // Sensitive field must NEVER record.
    client.setCapabilityFlags(fcitx::CapabilityFlag::Sensitive);
    send_text(engine, client, "This sensitive sentence must never be stored.");

    // Password field must NEVER record.
    client.setCapabilityFlags(fcitx::CapabilityFlag::Password);
    send_text(engine, client, "This password sentence must never be stored.");

    const std::filesystem::path corpus = engine.corpus_path();
    EXPECT(std::filesystem::exists(corpus));
    std::ifstream in(corpus);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    EXPECT(lines.size() == 1);
    if (lines.size() == 1) {
        auto obj = nlohmann::json::parse(lines[0]);
        EXPECT(obj["text"] == "This is a clean normal test sentence.");
    }
}

} // namespace

int main() {
    test_scrub_and_validate();
    test_record_permissions_and_dedup();
    test_engine_respects_sensitive_and_password();
    std::cout << "Corpus collector test failures: " << failures << '\n';
    return failures ? 1 : 0;
}
