#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <fcitx/addonfactory.h>
#include <fcitx/addonmanager.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/inputmethodentry.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include <fcitx/candidatelist.h>

#include "predictor/ai_reranker.h"
#include "predictor/context_buffer.h"
#include "predictor/corpus_collector.h"
#include "predictor/predictor.h"

namespace linuxcomplete {

class LinuxCompleteEngine;

// Candidate word in the popup list
class LinuxCompleteCandidate : public fcitx::CandidateWord {
public:
    LinuxCompleteCandidate(LinuxCompleteEngine* engine, const Candidate& candidate);
    void select(fcitx::InputContext* ic) const override;

private:
    LinuxCompleteEngine* engine_;
    std::string word_;
};

// Main engine class
class LinuxCompleteEngine : public fcitx::InputMethodEngineV2 {
public:
    using MainLoopDispatcher = std::function<void(std::function<void()>)>;

    LinuxCompleteEngine(fcitx::Instance* instance);
    ~LinuxCompleteEngine() override;

    // Called when input context is created
    void activate(const fcitx::InputMethodEntry& entry,
                  fcitx::InputContextEvent& event) override;

    // Called when input context is destroyed
    void deactivate(const fcitx::InputMethodEntry& entry,
                    fcitx::InputContextEvent& event) override;

    // Handle key events
    void keyEvent(const fcitx::InputMethodEntry& entry,
                  fcitx::KeyEvent& event) override;

    // Reset state
    void reset(const fcitx::InputMethodEntry& entry,
               fcitx::InputContextEvent& event) override;

    // List input methods provided by this engine
    std::vector<fcitx::InputMethodEntry> listInputMethods() override;

    // Commit a candidate word
    void commit_candidate(fcitx::InputContext* ic, const std::string& word);

    fcitx::Instance* instance() { return instance_; }

    // Inspection & test hooks
    struct ComposeHooks {
        std::function<bool(fcitx::InputContext*)> is_composing;
        std::function<std::optional<std::string>(fcitx::InputContext*, fcitx::KeySym)> process_compose_string;
        std::function<void(fcitx::InputContext*)> reset_compose;
    };

    const std::string& context_text() const { return context_buffer_.text(); }
    bool is_corpus_collection_enabled() const { return corpus_collector_.is_enabled(); }
    const std::string& corpus_path() const { return corpus_collector_.path(); }
    uint64_t current_generation() const { return generation_.load(std::memory_order_acquire); }
    void set_main_loop_dispatcher_for_test(MainLoopDispatcher dispatcher);
    void set_compose_hooks_for_test(ComposeHooks hooks);

private:
    struct AutoCorrectResult {
        bool applied = false;
        bool merge_previous_word = false;
        std::string replacement;
    };
    struct PendingAutocorrectUndo {
        bool active = false;
        fcitx::ICUUID ic_uuid{};
        std::string original;
        std::string replacement;
        bool merged_previous = false;
        std::string prev_word;
    };

    fcitx::Instance* instance_;
    std::unique_ptr<Predictor> predictor_;
    RollingContextBuffer context_buffer_;
    CorpusCollector corpus_collector_;
    std::string current_sentence_;
    std::unique_ptr<AsyncAiReranker> async_reranker_;
    std::atomic<uint64_t> generation_{0};
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    bool has_active_ic_ = false;
    fcitx::ICUUID active_ic_uuid_{};
    bool debug_logging_ = false;
    fcitx::ICUUID last_logged_bypass_uuid_{};
    std::string last_logged_bypass_reason_;
    MainLoopDispatcher main_loop_dispatcher_;
    ComposeHooks compose_hooks_;
    PendingAutocorrectUndo pending_undo_;
    int selected_index_ = -1;
    std::vector<Candidate> current_candidates_;  // Cached filtered candidates

    uint64_t bump_generation();
    void reset_context_and_generation();
    void append_sentence(const std::string& text);
    void pop_sentence_char();
    void replace_sentence_suffix(std::size_t codepoints, const std::string& text);
    void flush_sentence();
    void clear_sentence();
    void update_candidates(fcitx::InputContext* ic);
    void update_next_word_candidates(fcitx::InputContext* ic);
    fcitx::Text build_preedit_text(const std::string& buffer,
                                   const std::vector<Candidate>& candidates) const;
    void schedule_async_rerank(fcitx::InputContext* ic,
                               uint64_t gen,
                               std::vector<Candidate> candidates,
                               AiRerankRequest request,
                               std::string expected_buffer,
                               bool next_word_mode);
    void show_candidate_list(fcitx::InputContext* ic, const fcitx::Text& preedit);
    void clear_state(fcitx::InputContext* ic);
    bool is_bypass_field(fcitx::InputContext* ic) const;
    bool is_sensitive_field(fcitx::InputContext* ic) const;
    bool is_protected_field(fcitx::InputContext* ic) const;
    bool bypass_protected_field(fcitx::InputContext* ic);
    void debug_log_once(fcitx::InputContext* ic, const std::string& reason);
    bool is_composing_ic(fcitx::InputContext* ic) const;
    std::optional<std::string> process_compose_ic(fcitx::InputContext* ic, fcitx::KeySym sym);
    void reset_compose_ic(fcitx::InputContext* ic);
    bool handle_compose(fcitx::InputContext* ic, fcitx::KeyEvent& event);
    bool is_letter_key(const fcitx::Key& key, std::string& ch) const;
    bool is_cursor_jump_key(const fcitx::Key& key) const;
    AutoCorrectResult detect_space_autocorrect() const;
    bool apply_space_autocorrect(fcitx::InputContext* ic, bool& swallow_space);
};

// Factory for creating engine instances
class LinuxCompleteFactory : public fcitx::AddonFactory {
public:
    fcitx::AddonInstance* create(fcitx::AddonManager* manager) override {
        return new LinuxCompleteEngine(manager->instance());
    }
};

} // namespace linuxcomplete
