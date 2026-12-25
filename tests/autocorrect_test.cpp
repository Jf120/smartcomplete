#include "engine/engine.h"
#include "predictor/predictor.h"

#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx-utils/utf8.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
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

#define EXPECT_EQ(a, b)                                                        \
    do {                                                                       \
        const auto& _a = (a);                                                  \
        const auto& _b = (b);                                                  \
        if (_a != _b) {                                                        \
            std::cerr << "FAIL line " << __LINE__ << ": " #a " (" << _a        \
                      << ") != " #b " (" << _b << ")\n";                       \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

struct IsolatedHome {
    std::string previous = std::getenv("HOME") ? std::getenv("HOME") : "";
    bool had_home = std::getenv("HOME") != nullptr;
    std::filesystem::path path;

    IsolatedHome() {
        auto pattern = (std::filesystem::temp_directory_path() / "smartcomplete-phase5a-XXXXXX").string();
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        char* created = mkdtemp(buf.data());
        if (!created) throw std::runtime_error("mkdtemp failed");
        path = created;
        std::filesystem::create_directories(path / ".config" / "linuxcomplete");
        std::ofstream conf(path / ".config" / "linuxcomplete" / "linuxcomplete.conf");
        conf << R"({"languages":["en","es"],"auto_correct_enabled":true,"ai_rerank_enabled":false})";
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
    explicit Client(fcitx::InputContextManager& manager,
                    const std::string& program = "test-editor")
        : InputContext(manager, program) {
        created();
    }
    ~Client() override { destroy(); }
    const char* frontend() const override { return "test"; }
    std::string committed;
    std::string displayed_preedit;

    void sync_surrounding() {
        const auto len = fcitx::utf8::length(committed);
        surroundingText().setText(committed, static_cast<unsigned int>(len), static_cast<unsigned int>(len));
    }

private:
    void commitStringImpl(const std::string& text) override {
        committed += text;
        sync_surrounding();
    }
    void deleteSurroundingTextImpl(int offset, unsigned int size) override {
        if (offset < 0 && static_cast<unsigned int>(-offset) == size) {
            for (unsigned int i = 0; i < size && !committed.empty(); ++i) {
                std::size_t idx = committed.size() - 1;
                while (idx > 0 && (static_cast<unsigned char>(committed[idx]) & 0xC0) == 0x80) --idx;
                committed.erase(idx);
            }
            sync_surrounding();
        }
    }
    void forwardKeyImpl(const fcitx::ForwardKeyEvent&) override {}
    void updatePreeditImpl() override {
        displayed_preedit = inputPanel().clientPreedit().toString();
    }
};

bool send(linuxcomplete::LinuxCompleteEngine& engine, Client& client, const fcitx::Key& key) {
    fcitx::KeyEvent event(&client, key, false);
    engine.keyEvent(fcitx::InputMethodEntry("linuxcomplete", "SmartComplete", "*", "linuxcomplete"), event);
    return event.accepted();
}

void type_word(linuxcomplete::LinuxCompleteEngine& engine, Client& client, const std::string& word) {
    for (char ch : word) {
        send(engine, client, fcitx::Key(static_cast<fcitx::KeySym>(static_cast<unsigned char>(ch))));
    }
}

linuxcomplete::PredictorConfig make_config(const IsolatedHome& home) {
    linuxcomplete::PredictorConfig cfg;
    cfg.dict_dir = std::string(PHASE5A_DATA_DIR) + "/dict";
    cfg.user_dict_path = (home.path / "user" / "learned.txt").string();
    cfg.languages = {"en", "es"};
    cfg.auto_correct_enabled = true;
    cfg.ai_rerank_enabled = false;
    return cfg;
}

void test_english_typos() {
    IsolatedHome home;
    linuxcomplete::Predictor p(make_config(home));
    EXPECT(p.init());

    EXPECT_EQ(p.auto_correct("teh").value_or(""), std::string("the"));
    EXPECT_EQ(p.auto_correct("Teh").value_or(""), std::string("The"));
    EXPECT_EQ(p.auto_correct("mispelling").value_or(""), std::string("misspelling"));
    EXPECT_EQ(p.auto_correct("recieve").value_or(""), std::string("receive"));
    EXPECT_EQ(p.auto_correct("tomorow").value_or(""), std::string("tomorrow"));
    EXPECT_EQ(p.auto_correct("helo").value_or(""), std::string("hello"));
}

void test_spanish_typos_and_accents() {
    IsolatedHome home;
    linuxcomplete::Predictor p(make_config(home));
    EXPECT(p.init());

    EXPECT_EQ(p.auto_correct("tambien").value_or(""), std::string("también"));
    EXPECT_EQ(p.auto_correct("manana").value_or(""), std::string("mañana"));
    EXPECT_EQ(p.auto_correct("Manana").value_or(""), std::string("Mañana"));
    EXPECT_EQ(p.auto_correct("informacion").value_or(""), std::string("información"));
    EXPECT_EQ(p.auto_correct("espanol").value_or(""), std::string("español"));
    EXPECT_EQ(p.auto_correct("porqeu").value_or(""), std::string("porque"));
    EXPECT_EQ(p.auto_correct("gracais").value_or(""), std::string("gracias"));
}

void test_ambiguous_and_safety_guards() {
    IsolatedHome home;
    linuxcomplete::Predictor p(make_config(home));
    EXPECT(p.init());

    // Ambiguous ASCII spellings must NEVER be blindly auto-accented.
    for (const char* w : {"esta", "si", "mas", "como", "que", "solo", "tu", "el", "mi", "de", "se", "te"}) {
        EXPECT(!p.auto_correct(w).has_value());
    }

    // Acronyms, mixedCase, digits, symbols, and short words must NEVER be touched.
    for (const char* w : {"API", "NPU", "camelCase", "v2", "foo_bar", "ab", "ok"}) {
        EXPECT(!p.auto_correct(w).has_value());
    }

    // Common valid EN/ES words must remain untouched.
    for (const char* w : {"hello", "receive", "tomorrow", "gracias", "porque", "hola"}) {
        EXPECT(!p.auto_correct(w).has_value());
    }
}

void test_same_length_popup_correction() {
    IsolatedHome home;
    linuxcomplete::Predictor p(make_config(home));
    EXPECT(p.init());

    const auto teh_cands = p.predict("teh");
    bool found_the = false;
    for (const auto& c : teh_cands) {
        if (c.word == "the" || c.word == "The") found_the = true;
    }
    EXPECT(found_the);

    // Also verify engine keeps same-length correction in candidate list.
    fcitx::InputContextManager manager;
    Client client(manager);
    client.setCapabilityFlags(fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit,
                                                     fcitx::CapabilityFlag::SurroundingText});
    linuxcomplete::LinuxCompleteEngine engine(nullptr);
    type_word(engine, client, "recieve");
    auto list = client.inputPanel().candidateList();
    EXPECT(list != nullptr);
    bool found_receive = false;
    if (list) {
        for (int i = 0; i < list->size(); ++i) {
            const std::string w = list->candidate(i).text().toString();
            if (w == "receive" || w == "Receive") found_receive = true;
        }
    }
    EXPECT(found_receive);
}

void test_space_autocorrect_and_backspace_undo() {
    IsolatedHome home;
    fcitx::InputContextManager manager;
    Client client(manager);
    client.setCapabilityFlags(fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit,
                                                     fcitx::CapabilityFlag::SurroundingText});
    {
        linuxcomplete::LinuxCompleteEngine engine(nullptr);

        // First time: "teh" + Space -> "the "
        type_word(engine, client, "teh");
        send(engine, client, fcitx::Key(FcitxKey_space));
        EXPECT_EQ(client.committed, std::string("the "));

        // Immediate Backspace reverts to "teh" and adds "teh" to never_autocorrect.txt
        EXPECT(send(engine, client, fcitx::Key(FcitxKey_BackSpace)));
        EXPECT_EQ(client.committed, std::string("teh"));

        // Clear word and type "teh" + Space again: must NOT autocorrect.
        send(engine, client, fcitx::Key(FcitxKey_space));
        EXPECT_EQ(client.committed, std::string("teh "));
        type_word(engine, client, "teh");
        send(engine, client, fcitx::Key(FcitxKey_space));
        EXPECT_EQ(client.committed, std::string("teh teh "));
    }

    // Verify persistence across engine restart.
    const auto never_path = home.path / ".local" / "share" / "linuxcomplete" / "user" / "never_autocorrect.txt";
    EXPECT(std::filesystem::exists(never_path));
    {
        Client client2(manager);
        client2.setCapabilityFlags(fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit,
                                                          fcitx::CapabilityFlag::SurroundingText});
        linuxcomplete::LinuxCompleteEngine engine2(nullptr);
        type_word(engine2, client2, "teh");
        send(engine2, client2, fcitx::Key(FcitxKey_space));
        EXPECT_EQ(client2.committed, std::string("teh "));
    }
}

void test_personal_bigram_learning() {
    IsolatedHome home;
    linuxcomplete::Predictor p(make_config(home));
    EXPECT(p.init());

    // Train personal phrase "buenos tacos" 3 times — should beat generic bigrams quickly.
    for (int i = 0; i < 3; ++i) {
        p.on_sentence_boundary();
        p.on_word_accepted("buenos");
        p.on_word_accepted("tacos");
    }
    p.on_sentence_boundary();
    p.on_word_accepted("buenos");
    const auto next = p.predict_next_word();
    EXPECT(!next.empty());
    if (!next.empty()) {
        EXPECT_EQ(next.front().word, std::string("tacos"));
    }
}

void test_escape_commits_literal_and_prevents_autocorrect() {
    IsolatedHome home;
    fcitx::InputContextManager manager;
    Client client(manager);
    client.setCapabilityFlags(fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit,
                                                     fcitx::CapabilityFlag::SurroundingText});
    linuxcomplete::LinuxCompleteEngine engine(nullptr);

    // Mid-word Escape must commit literal "teh" (never delete it) and dismiss popup.
    type_word(engine, client, "teh");
    EXPECT(send(engine, client, fcitx::Key(FcitxKey_Escape)));
    EXPECT_EQ(client.committed, std::string("teh"));
    EXPECT(client.displayed_preedit.empty());
    EXPECT(client.inputPanel().candidateList() == nullptr);

    // Subsequent "teh" + Space must NOT autocorrect back to "the ".
    send(engine, client, fcitx::Key(FcitxKey_space));
    type_word(engine, client, "teh");
    send(engine, client, fcitx::Key(FcitxKey_space));
    EXPECT_EQ(client.committed, std::string("teh teh "));
}

void test_backspace_without_surrounding_text_learns_rejection() {
    IsolatedHome home;
    fcitx::InputContextManager manager;
    Client client(manager);
    // Explicitly omit CapabilityFlag::SurroundingText (like Electron/some browsers).
    client.setCapabilityFlags(fcitx::CapabilityFlag::Preedit);
    linuxcomplete::LinuxCompleteEngine engine(nullptr);

    // First time: "teh" + Space -> "the "
    type_word(engine, client, "teh");
    send(engine, client, fcitx::Key(FcitxKey_space));
    EXPECT_EQ(client.committed, std::string("the "));

    // Backspace passes through to the app, AND still records "teh" in never_autocorrect.
    EXPECT(!send(engine, client, fcitx::Key(FcitxKey_BackSpace)));

    // Re-typing "teh" + Space must NOT autocorrect back to "the ".
    type_word(engine, client, "teh");
    send(engine, client, fcitx::Key(FcitxKey_space));
    EXPECT_EQ(client.committed, std::string("the teh "));
}

} // namespace

int main() {
    test_english_typos();
    test_spanish_typos_and_accents();
    test_ambiguous_and_safety_guards();
    test_same_length_popup_correction();
    test_space_autocorrect_and_backspace_undo();
    test_escape_commits_literal_and_prevents_autocorrect();
    test_backspace_without_surrounding_text_learns_rejection();
    test_personal_bigram_learning();
    std::cout << "Autocorrect test failures: " << failures << '\n';
    return failures ? 1 : 0;
}
