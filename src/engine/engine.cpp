#include "engine/engine.h"
#include "engine/engine_config.h"
#include "predictor/text_utils.h"

#include <fcitx-utils/utf8.h>
#include <fcitx/candidatelist.h>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>

namespace linuxcomplete {

// ═══════════════════════════════════════════
// LinuxCompleteCandidate
// ═══════════════════════════════════════════

LinuxCompleteCandidate::LinuxCompleteCandidate(LinuxCompleteEngine* engine,
                                                 const Candidate& candidate)
    : fcitx::CandidateWord(fcitx::Text(candidate.word)),
      engine_(engine),
      word_(candidate.word) {}

void LinuxCompleteCandidate::select(fcitx::InputContext* ic) const {
    engine_->commit_candidate(ic, word_);
}

// ═══════════════════════════════════════════
// LinuxCompleteEngine — construction
// ═══════════════════════════════════════════

LinuxCompleteEngine::LinuxCompleteEngine(fcitx::Instance* instance)
    : instance_(instance) {
    PredictorConfig config;

    const char* home_raw = std::getenv("HOME");
    std::string home = home_raw ? home_raw : "";
    std::string config_dir = home + "/.local/share/linuxcomplete";
    auto user_config_path = std::filesystem::path(home) / ".config" / "linuxcomplete" / "linuxcomplete.conf";
    auto system_config_path = std::filesystem::path(CONFIG_INSTALL_DIR) / "linuxcomplete.conf";

    load_predictor_config_from_file(system_config_path, config);
    if (std::filesystem::exists(user_config_path)) {
        load_predictor_config_from_file(user_config_path, config);
    }

    if (std::filesystem::exists(config_dir + "/dict")) {
        config.dict_dir = config_dir + "/dict";
    } else if (std::filesystem::exists(std::string(DICT_INSTALL_DIR))) {
        config.dict_dir = DICT_INSTALL_DIR;
    }

    config.user_dict_path = config_dir + "/user/learned.txt";
    // Default UI-managed key file (Quickshell Settings → API Keys writes here).
    // Config can override via "ai_api_key_file" to use a different path.
    if (config.ai_api_key_file.empty()) {
        config.ai_api_key_file =
            (std::filesystem::path(home) / ".config" / "linuxcomplete" / "api_keys.json").string();
    }
    apply_predictor_env_overrides(config);

    if (const char* dbg = std::getenv("LINUXCOMPLETE_DEBUG")) {
        debug_logging_ = (std::string(dbg) == "1" || std::string(dbg) == "true");
    }

    context_buffer_ = RollingContextBuffer(config.context_buffer_max_chars);
    const std::string corpus_path =
        !config.training_corpus_path.empty()
            ? config.training_corpus_path
            : (std::filesystem::path(home) / ".local" / "share" / "smartcomplete" / "training" / "corpus.jsonl").string();
    corpus_collector_ = CorpusCollector(config.collect_training_data, corpus_path);

    AiRerankerConfig ai_config;
    ai_config.enabled = config.ai_rerank_enabled;
    ai_config.smart_fallback = config.ai_smart_fallback;
    ai_config.debug_logging = config.ai_debug_logging;
    ai_config.model = config.ai_model;
    ai_config.timeout_ms = config.ai_timeout_ms;
    ai_config.uncertainty_gap_threshold = config.ai_uncertainty_gap_threshold;
    ai_config.max_cache_entries = static_cast<std::size_t>(std::max(1, config.ai_max_cache_entries));
    ai_config.api_base = config.ai_api_base;
    ai_config.api_key_env = config.ai_api_key_env;
    ai_config.api_key_file = config.ai_api_key_file;
    ai_config.debounce_ms = config.ai_debounce_ms;
    ai_config.unix_socket_path = config.ai_unix_socket_path;
    ai_config.mode = config.ai_mode;
    ai_config.max_generated_words = config.ai_max_words;
    async_reranker_ = std::make_unique<AsyncAiReranker>(std::move(ai_config));

    predictor_ = std::make_unique<Predictor>(config);
    predictor_->init();

    std::cout << "[SmartComplete] Engine initialized" << std::endl;
}

LinuxCompleteEngine::~LinuxCompleteEngine() {
    alive_->store(false, std::memory_order_release);
    // Stop and join the async worker BEFORE tearing down predictor state.
    async_reranker_.reset();
    if (predictor_) predictor_->save();
}

void LinuxCompleteEngine::set_main_loop_dispatcher_for_test(MainLoopDispatcher dispatcher) {
    main_loop_dispatcher_ = std::move(dispatcher);
}

void LinuxCompleteEngine::set_compose_hooks_for_test(ComposeHooks hooks) {
    compose_hooks_ = std::move(hooks);
}

uint64_t LinuxCompleteEngine::bump_generation() {
    const uint64_t next = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (async_reranker_) {
        async_reranker_->cancel(next);
    }
    return next;
}

void LinuxCompleteEngine::reset_context_and_generation() {
    context_buffer_.clear();
    bump_generation();
}

void LinuxCompleteEngine::append_sentence(const std::string& text) {
    if (!corpus_collector_.is_enabled() || text.empty()) return;
    current_sentence_ += text;
    if (current_sentence_.size() > 512) {
        flush_sentence();
    }
}

void LinuxCompleteEngine::pop_sentence_char() {
    if (!corpus_collector_.is_enabled() || current_sentence_.empty()) return;
    std::size_t i = current_sentence_.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(current_sentence_[i]) & 0xC0) == 0x80) --i;
    current_sentence_.erase(i);
}

void LinuxCompleteEngine::replace_sentence_suffix(std::size_t codepoints, const std::string& text) {
    if (!corpus_collector_.is_enabled()) return;
    for (std::size_t k = 0; k < codepoints && !current_sentence_.empty(); ++k) {
        pop_sentence_char();
    }
    current_sentence_ += text;
}

void LinuxCompleteEngine::flush_sentence() {
    if (corpus_collector_.is_enabled() && !current_sentence_.empty()) {
        corpus_collector_.record(current_sentence_);
    }
    current_sentence_.clear();
}

void LinuxCompleteEngine::clear_sentence() {
    current_sentence_.clear();
}

// ═══════════════════════════════════════════
// Fcitx5 lifecycle
// ═══════════════════════════════════════════

std::vector<fcitx::InputMethodEntry> LinuxCompleteEngine::listInputMethods() {
    std::vector<fcitx::InputMethodEntry> result;
    result.emplace_back(std::move(
        fcitx::InputMethodEntry("linuxcomplete", "SmartComplete", "*", "linuxcomplete")
            .setIcon("linuxcomplete")
            .setLabel("SC")
    ));
    return result;
}

void LinuxCompleteEngine::activate(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) {
    if (predictor_) predictor_->clear_buffer();
    reset_context_and_generation();
    if (auto* ic = event.inputContext()) {
        active_ic_uuid_ = ic->uuid();
        has_active_ic_ = true;
    } else {
        has_active_ic_ = false;
    }
    current_candidates_.clear();
    selected_index_ = -1;
}

void LinuxCompleteEngine::deactivate(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) {
    reset_compose_ic(event.inputContext());
    if (predictor_) predictor_->clear_buffer();
    flush_sentence();
    reset_context_and_generation();
    has_active_ic_ = false;
    pending_undo_.active = false;
    current_candidates_.clear();
    clear_state(event.inputContext());
}

void LinuxCompleteEngine::reset(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) {
    reset_compose_ic(event.inputContext());
    if (predictor_) predictor_->clear_buffer();
    flush_sentence();
    reset_context_and_generation();
    has_active_ic_ = false;
    pending_undo_.active = false;
    current_candidates_.clear();
    clear_state(event.inputContext());
}

// ═══════════════════════════════════════════
// Key event handling
// ═══════════════════════════════════════════

bool LinuxCompleteEngine::is_bypass_field(fcitx::InputContext* ic) const {
    if (!ic) return false;
    const auto flags = ic->capabilityFlags();
    return flags.test(fcitx::CapabilityFlag::Url) ||
           flags.test(fcitx::CapabilityFlag::Password);
}

bool LinuxCompleteEngine::is_sensitive_field(fcitx::InputContext* ic) const {
    if (!ic) return false;
    return ic->capabilityFlags().test(fcitx::CapabilityFlag::Sensitive);
}

bool LinuxCompleteEngine::is_protected_field(fcitx::InputContext* ic) const {
    return is_bypass_field(ic) || is_sensitive_field(ic);
}

void LinuxCompleteEngine::debug_log_once(fcitx::InputContext* ic, const std::string& reason) {
    if (!debug_logging_ || !ic) return;
    if (last_logged_bypass_uuid_ == ic->uuid() && last_logged_bypass_reason_ == reason) return;
    last_logged_bypass_uuid_ = ic->uuid();
    last_logged_bypass_reason_ = reason;
    std::cerr << "[SmartComplete][debug] program=\"" << ic->program()
              << "\" reason=" << reason << std::endl;
}

bool LinuxCompleteEngine::bypass_protected_field(fcitx::InputContext* ic) {
    if (!is_bypass_field(ic)) return false;
    debug_log_once(ic, ic->capabilityFlags().test(fcitx::CapabilityFlag::Password)
                           ? "bypass:Password"
                           : "bypass:Url");
    // Never inject a completion or retain context from URL/password fields.
    clear_sentence();
    if (predictor_) predictor_->on_sentence_boundary();
    reset_context_and_generation();
    current_candidates_.clear();
    clear_state(ic);
    return true;
}

bool LinuxCompleteEngine::is_composing_ic(fcitx::InputContext* ic) const {
    if (!ic) return false;
    if (compose_hooks_.is_composing) return compose_hooks_.is_composing(ic);
    return instance_ ? instance_->isComposing(ic) : false;
}

std::optional<std::string> LinuxCompleteEngine::process_compose_ic(fcitx::InputContext* ic,
                                                                   fcitx::KeySym sym) {
    if (!ic) return std::nullopt;
    if (compose_hooks_.process_compose_string) {
        return compose_hooks_.process_compose_string(ic, sym);
    }
    return instance_ ? instance_->processComposeString(ic, sym) : std::nullopt;
}

void LinuxCompleteEngine::reset_compose_ic(fcitx::InputContext* ic) {
    if (!ic) return;
    if (compose_hooks_.reset_compose) {
        compose_hooks_.reset_compose(ic);
        return;
    }
    if (instance_) instance_->resetCompose(ic);
}

bool LinuxCompleteEngine::handle_compose(fcitx::InputContext* ic, fcitx::KeyEvent& event) {
    if (!ic || (!instance_ && !compose_hooks_.process_compose_string)) return false;

    const auto key = event.key();
    const bool was_composing = is_composing_ic(ic);

    if (key.states().test(fcitx::KeyState::Ctrl) ||
        key.states().test(fcitx::KeyState::Alt)) {
        if (was_composing) reset_compose_ic(ic);
        return false;
    }

    const auto sym = key.sym();
    const bool is_trigger =
        (sym == FcitxKey_Multi_key) ||
        (sym >= FcitxKey_dead_grave && sym <= FcitxKey_dead_greek);
    if (!was_composing && !is_trigger) return false;
    if (was_composing && key.isModifier()) return false;

    const bool allow_context =
        !is_protected_field(ic) &&
        !(predictor_ && predictor_->is_program_disabled(ic->program()));
    if (!allow_context) {
        reset_context_and_generation();
    }

    if (predictor_ && !predictor_->buffer().empty()) {
        const std::string buf = predictor_->buffer();
        ic->commitString(buf);
        if (allow_context) {
            context_buffer_.append(buf);
            append_sentence(buf);
            bump_generation();
        }
        predictor_->clear_buffer();
        current_candidates_.clear();
        clear_state(ic);
    }

    const auto composed = process_compose_ic(ic, sym);
    if (!composed.has_value()) {
        reset_compose_ic(ic);
        if (was_composing) {
            event.filterAndAccept();
            return true;
        }
        return false;
    }
    if (composed->empty()) {
        event.filterAndAccept();
        return true;
    }

    ic->commitString(*composed);
    if (allow_context) {
        context_buffer_.append(*composed);
        append_sentence(*composed);
        bump_generation();
    }
    event.filterAndAccept();
    return true;
}

void LinuxCompleteEngine::keyEvent(const fcitx::InputMethodEntry&, fcitx::KeyEvent& event) {
    auto* ic = event.inputContext();
    auto key = event.key();
    if (event.isRelease()) return;
    if (handle_compose(ic, event)) return;
    if (bypass_protected_field(ic)) return;

    // Reset rolling context whenever focus moves to a different input context.
    if (!has_active_ic_ || active_ic_uuid_ != ic->uuid()) {
        active_ic_uuid_ = ic->uuid();
        has_active_ic_ = true;
        pending_undo_.active = false;
        flush_sentence();
        if (predictor_) predictor_->on_sentence_boundary();
        reset_context_and_generation();
    }

    const bool sensitive = is_sensitive_field(ic);
    if (sensitive) {
        debug_log_once(ic, "sensitive:tier1_only");
        clear_sentence();
        reset_context_and_generation();
    }

    // Keep application shortcuts out of prediction and candidate acceptance.
    // Flush only literal input, never the highlighted completion.
    if (key.states().test(fcitx::KeyState::Ctrl) ||
        key.states().test(fcitx::KeyState::Alt) ||
        key.states().test(fcitx::KeyState::Super) ||
        key.sym() == FcitxKey_Control_L || key.sym() == FcitxKey_Control_R ||
        key.sym() == FcitxKey_Alt_L || key.sym() == FcitxKey_Alt_R ||
        key.sym() == FcitxKey_Super_L || key.sym() == FcitxKey_Super_R) {
        if (!predictor_->buffer().empty()) {
            ic->commitString(predictor_->buffer());
            predictor_->clear_buffer();
        }
        clear_sentence();
        reset_context_and_generation();
        current_candidates_.clear();
        clear_state(ic);
        return;
    }
    // Pressing Shift alone must not split an in-progress word.
    if (key.sym() == FcitxKey_Shift_L || key.sym() == FcitxKey_Shift_R) return;

    // ── Pass-through for blocklisted programs (terminals, shells) ──
    // Shell tab-completion + autocorrection would fight each other,
    // and emoji shortcodes in a terminal are just noise.
    // Matches exactly, or by prefix for entries >= 4 chars.
    if (predictor_ && predictor_->is_program_disabled(ic->program())) {
        debug_log_once(ic, "bypass:blocklist");
        // Flush any pending buffer and stay out of the way.
        if (!predictor_->buffer().empty()) {
            ic->commitString(predictor_->buffer());
            predictor_->clear_buffer();
            current_candidates_.clear();
            clear_state(ic);
        }
        clear_sentence();
        reset_context_and_generation();
        return; // Let Fcitx5 forward the raw key unchanged.
    }

    // Helper: flush buffer as raw text + commit punctuation.
    auto flush_buffer_with_punct = [&](const std::string& punct, bool sentence_end) {
        if (!predictor_->buffer().empty()) {
            const std::string buf = predictor_->buffer();
            if (!sensitive && buf.length() >= 3) predictor_->learn_word(buf);
            ic->commitString(buf);
            if (!sensitive) {
                context_buffer_.append(buf);
                append_sentence(buf);
            }
            predictor_->on_word_boundary();
        }
        ic->commitString(punct);
        if (!sensitive) {
            context_buffer_.append(punct);
            append_sentence(punct);
            bump_generation();
        }
        if (sentence_end) {
            flush_sentence();
            predictor_->on_sentence_boundary();
        }
        current_candidates_.clear();
        clear_state(ic);
        event.filterAndAccept();
    };

    // ── Arrow navigation ──
    if (key.check(FcitxKey_Down) || key.check(FcitxKey_Up) ||
        (!current_candidates_.empty() &&
         (key.check(FcitxKey_Right) || key.check(FcitxKey_Left)))) {
        if (current_candidates_.empty()) {
            reset_context_and_generation();
            return;
        }
        // Freeze the visible list against late async replies while navigating.
        bump_generation();
        const bool next = key.check(FcitxKey_Down) || key.check(FcitxKey_Right);
        const int n = static_cast<int>(current_candidates_.size());
        // Fcitx5's candidate list shows the first item as visually-highlighted by
        // default. So treat unset/-1 as "cursor is at 0" before advancing, or the
        // internal index drifts one step behind the highlight and Tab commits the
        // wrong word.
        const int base = (selected_index_ < 0) ? 0 : selected_index_;
        selected_index_ = next
            ? (base + 1) % n
            : (base - 1 + n) % n;
        auto& panel = ic->inputPanel();
        auto list = panel.candidateList();
        if (list) {
            auto* cursor = list->toCursorMovable();
            if (cursor) next ? cursor->nextCandidate() : cursor->prevCandidate();
            ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
        }
        event.filterAndAccept();
        return;
    }

    // ── Cursor jump keys: reset rolling context ──
    if (is_cursor_jump_key(key)) {
        if (!predictor_->buffer().empty()) {
            ic->commitString(predictor_->buffer());
            predictor_->clear_buffer();
        }
        clear_sentence();
        reset_context_and_generation();
        current_candidates_.clear();
        clear_state(ic);
        return;
    }

    // ── Tab: accept candidate ──
    if (key.check(FcitxKey_Tab)) {
        if (!current_candidates_.empty()) {
            int idx = (selected_index_ >= 0) ? selected_index_ : 0;
            if (idx >= static_cast<int>(current_candidates_.size())) idx = 0;
            commit_candidate(ic, current_candidates_[idx].word);
            event.filterAndAccept();
            return;
        }
        return;
    }

    // ── Enter: commit raw buffer and let the app insert a newline ──
    if (key.check(FcitxKey_Return) || key.check(FcitxKey_KP_Enter)) {
        if (!predictor_->buffer().empty()) {
            const std::string buf = predictor_->buffer();
            if (!sensitive && buf.length() >= 3) predictor_->learn_word(buf);
            ic->commitString(buf);
            if (!sensitive) append_sentence(buf);
            predictor_->on_word_boundary();
        }
        flush_sentence();
        predictor_->on_sentence_boundary();
        reset_context_and_generation();
        current_candidates_.clear();
        clear_state(ic);
        return;
    }

    // ── Escape: commit literal buffer, dismiss suggestions, and block autocorrect ──
    if (key.check(FcitxKey_Escape)) {
        if (!predictor_->buffer().empty()) {
            const std::string buf = predictor_->buffer();
            ic->commitString(buf);
            if (!sensitive) {
                context_buffer_.append(buf);
                append_sentence(buf);
                predictor_->reject_autocorrect(buf);
            }
            predictor_->on_word_boundary();
            pending_undo_.active = false;
            bump_generation();
            current_candidates_.clear();
            clear_state(ic);
            event.filterAndAccept();
        } else if (!current_candidates_.empty()) {
            pending_undo_.active = false;
            bump_generation();
            current_candidates_.clear();
            clear_state(ic);
            event.filterAndAccept();
        }
        return;
    }

    // ── Space: autocorrect + next-word ──
    if (key.check(FcitxKey_space)) {
        bool swallow = false;
        if (apply_space_autocorrect(ic, swallow)) {
            current_candidates_.clear();
            selected_index_ = -1;
            update_next_word_candidates(ic);
            if (swallow) event.filterAndAccept();
            return;
        }
        if (!predictor_->buffer().empty()) {
            const std::string buf = predictor_->buffer();
            if (!sensitive && buf.length() >= 3) predictor_->learn_word(buf);
            ic->commitString(buf + " ");
            if (!sensitive) {
                context_buffer_.append(buf + " ");
                append_sentence(buf + " ");
            }
            predictor_->on_word_boundary();
        } else {
            ic->commitString(" ");
            if (!sensitive) {
                context_buffer_.append(" ");
                append_sentence(" ");
            }
        }
        current_candidates_.clear();
        selected_index_ = -1;
        update_next_word_candidates(ic);
        event.filterAndAccept();
        return;
    }

    // ── Apostrophe ──
    if (key.check(FcitxKey_apostrophe)) {
        predictor_->push_char("'");
        update_candidates(ic);
        event.filterAndAccept();
        return;
    }

    // ── Sentence-ending punctuation (.!?) ──
    if (key.check(FcitxKey_period) || key.check(FcitxKey_exclam) || key.check(FcitxKey_question)) {
        std::string p = key.check(FcitxKey_exclam) ? "!" : (key.check(FcitxKey_question) ? "?" : ".");
        flush_buffer_with_punct(p, true);
        return;
    }

    // ── Colon: emoji mode ──
    if (key.check(FcitxKey_colon)) {
        if (predictor_->buffer().empty() || predictor_->buffer()[0] == ':') {
            predictor_->push_char(":");
            update_candidates(ic);
            event.filterAndAccept();
            return;
        }
        flush_buffer_with_punct(":", false);
        return;
    }

    // ── Comma / semicolon ──
    if (key.check(FcitxKey_comma) || key.check(FcitxKey_semicolon)) {
        std::string p = key.check(FcitxKey_semicolon) ? ";" : ",";
        flush_buffer_with_punct(p, false);
        return;
    }

    // ── Backspace ──
    if (key.check(FcitxKey_BackSpace)) {
        if (!predictor_->buffer().empty()) {
            pending_undo_.active = false;
            predictor_->pop_char();
            update_candidates(ic);
            event.filterAndAccept();
        } else if (pending_undo_.active && pending_undo_.ic_uuid == ic->uuid()) {
            if (ic->capabilityFlags().test(fcitx::CapabilityFlag::SurroundingText) &&
                ic->surroundingText().isValid()) {
                const auto del =
                    static_cast<unsigned int>(fcitx::utf8::length(pending_undo_.replacement)) + 1u;
                const std::string restore =
                    pending_undo_.merged_previous
                        ? (pending_undo_.prev_word + " " + pending_undo_.original)
                        : pending_undo_.original;
                ic->deleteSurroundingText(-static_cast<int>(del), del);
                ic->commitString(restore);
                if (!sensitive) {
                    context_buffer_.replace_suffix(del, restore);
                    replace_sentence_suffix(del, restore);
                    predictor_->reject_autocorrect(pending_undo_.original);
                }
                bump_generation();
                pending_undo_.active = false;
                current_candidates_.clear();
                clear_state(ic);
                event.filterAndAccept();
            } else {
                // App doesn't expose SurroundingText (e.g. Electron/some browsers):
                // still record the rejection permanently, and let BackSpace pass through.
                if (!sensitive) {
                    predictor_->reject_autocorrect(pending_undo_.original);
                }
                pending_undo_.active = false;
                context_buffer_.pop_char();
                pop_sentence_char();
                bump_generation();
            }
        } else {
            pending_undo_.active = false;
            context_buffer_.pop_char();
            pop_sentence_char();
            bump_generation();
        }
        return;
    }

    // Any key other than immediate Backspace clears the pending autocorrect undo.
    pending_undo_.active = false;

    // ── Letter input ──
    std::string ch;
    if (is_letter_key(key, ch)) {
        predictor_->push_char(ch);
        update_candidates(ic);
        event.filterAndAccept();
        return;
    }

    // ── Any other key: flush buffer, update/reset context, pass through ──
    if (!predictor_->buffer().empty()) {
        const std::string buf = predictor_->buffer();
        ic->commitString(buf);
        if (!sensitive) context_buffer_.append(buf);
        predictor_->clear_buffer();
        current_candidates_.clear();
        clear_state(ic);
    }

    const auto sym = key.sym();
    if (!sensitive && sym >= 0x20 && sym <= 0x7e) {
        const std::string s(1, static_cast<char>(sym));
        context_buffer_.append(s);
        append_sentence(s);
        bump_generation();
    } else {
        clear_sentence();
        reset_context_and_generation();
    }
}

// ═══════════════════════════════════════════
// Candidate commit & UI rendering
// ═══════════════════════════════════════════

void LinuxCompleteEngine::commit_candidate(fcitx::InputContext* ic, const std::string& word) {
    if (bypass_protected_field(ic)) return;
    const bool sensitive = is_sensitive_field(ic);
    const std::string buffer = predictor_->buffer();

    // Emoji candidate: extract emoji character before the space.
    if (!buffer.empty() && buffer[0] == ':' && word.length() >= 2) {
        auto sp = word.find(' ');
        const std::string emoji = sp != std::string::npos ? word.substr(0, sp) : word;
        ic->commitString(emoji);
        if (!sensitive) {
            context_buffer_.append(emoji);
            bump_generation();
        }
        predictor_->clear_buffer();
        current_candidates_.clear();
        clear_state(ic);
        return;
    }

    const std::string final_word = text_utils::match_case_to_buffer(buffer, word);
    if (!sensitive) {
        if (final_word.find(' ') != std::string::npos)
            predictor_->on_text_accepted(final_word);
        else
            predictor_->on_word_accepted(final_word);
    }

    ic->commitString(final_word);
    if (!sensitive) {
        context_buffer_.append(final_word);
        append_sentence(final_word);
        bump_generation();
    }
    predictor_->clear_buffer();
    current_candidates_.clear();
    clear_state(ic);
}

fcitx::Text LinuxCompleteEngine::build_preedit_text(const std::string& buffer,
                                                    const std::vector<Candidate>& candidates) const {
    fcitx::Text preedit;
    if (buffer.empty()) return preedit;

    preedit.append(buffer);
    preedit.setCursor(fcitx::utf8::length(buffer));
    if (!candidates.empty()) {
        // Ghost text: show the best completion inline.
        const auto& best = candidates[0].word;
        // Corrections such as dont -> don't are not literal suffixes.
        if (best.length() > buffer.length() &&
            text_utils::to_lower_ascii(best).rfind(text_utils::to_lower_ascii(buffer), 0) == 0) {
            preedit.append(best.substr(buffer.length()), fcitx::TextFormatFlag::Underline);
        }
    }
    return preedit;
}

void LinuxCompleteEngine::schedule_async_rerank(fcitx::InputContext* ic,
                                                uint64_t gen,
                                                std::vector<Candidate> candidates,
                                                AiRerankRequest request,
                                                std::string expected_buffer,
                                                bool next_word_mode) {
    if (!ic || is_protected_field(ic) || !async_reranker_ || !async_reranker_->is_enabled()) {
        return;
    }
    if (!async_reranker_->should_rerank(candidates, request)) {
        return;
    }

    auto ic_ref = ic->watch();
    auto alive = alive_;
    async_reranker_->submit(
        gen,
        std::move(candidates),
        std::move(request),
        [this, ic_ref, alive, expected_buffer = std::move(expected_buffer), next_word_mode](
            uint64_t done_gen, std::vector<Candidate> ranked) mutable {
            auto ui_task = [this, ic_ref, alive, done_gen, ranked = std::move(ranked),
                            expected_buffer = std::move(expected_buffer), next_word_mode]() mutable {
                if (!alive->load(std::memory_order_acquire)) return;
                if (done_gen != generation_.load(std::memory_order_acquire)) return;
                auto* target_ic = ic_ref.get();
                if (!target_ic) return;
                if (bypass_protected_field(target_ic) || is_sensitive_field(target_ic)) return;
                if (!predictor_ || predictor_->buffer() != expected_buffer) return;

                current_candidates_ = std::move(ranked);
                selected_index_ = -1;
                const fcitx::Text preedit = next_word_mode
                    ? fcitx::Text()
                    : build_preedit_text(expected_buffer, current_candidates_);
                show_candidate_list(target_ic, preedit);
            };

            if (instance_ != nullptr) {
                instance_->eventDispatcher().scheduleWithContext(ic_ref, std::move(ui_task));
            } else if (main_loop_dispatcher_) {
                main_loop_dispatcher_(std::move(ui_task));
            }
        });
}

void LinuxCompleteEngine::update_candidates(fcitx::InputContext* ic) {
    const uint64_t gen = bump_generation();
    auto& panel = ic->inputPanel();
    panel.reset();
    current_candidates_.clear();
    selected_index_ = -1;

    const std::string buffer = predictor_->buffer();
    if (buffer.empty()) {
        ic->updatePreedit();
        ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
        return;
    }

    // Emoji shortcode mode (:smile, :heart, etc.)
    if (buffer.length() >= 2 && buffer[0] == ':') {
        auto emoji_results = predictor_->predict_emoji(buffer);
        if (!emoji_results.empty()) {
            fcitx::Text preedit;
            preedit.append(buffer);
            preedit.setCursor(fcitx::utf8::length(buffer));
            for (const auto& c : emoji_results) current_candidates_.push_back(c);
            show_candidate_list(ic, preedit);
            return;
        }
    }

    // Normal prefix prediction (instant Tier 1).
    if (predictor_->should_predict()) {
        auto candidates = predictor_->predict(buffer);
        for (const auto& c : candidates) {
            if (c.word == buffer || (!c.is_correction && c.word.length() <= buffer.length())) continue;
            current_candidates_.push_back(c);
        }

        if (!is_sensitive_field(ic) && async_reranker_ && async_reranker_->is_enabled()) {
            AiRerankRequest req{
                buffer,
                predictor_->previous_word(),
                predictor_->last_word(),
                predictor_->sentence_start(),
                false,
                context_buffer_.with_prefix(buffer),
            };
            if (auto cached = async_reranker_->try_cached_rerank(current_candidates_, req)) {
                current_candidates_ = std::move(*cached);
            } else {
                schedule_async_rerank(ic, gen, current_candidates_, std::move(req), buffer, false);
            }
        }
    }

    const fcitx::Text preedit = build_preedit_text(buffer, current_candidates_);
    show_candidate_list(ic, preedit);
}

void LinuxCompleteEngine::update_next_word_candidates(fcitx::InputContext* ic) {
    const uint64_t gen = bump_generation();
    auto& panel = ic->inputPanel();
    panel.reset();
    current_candidates_.clear();
    selected_index_ = -1;

    if (predictor_->can_predict_next()) {
        for (const auto& ng : predictor_->predict_next_word()) {
            current_candidates_.push_back({ng.word, ng.score});
        }

        if (!is_sensitive_field(ic) && async_reranker_ && async_reranker_->is_enabled()) {
            AiRerankRequest req{
                "",
                predictor_->previous_word(),
                predictor_->last_word(),
                predictor_->sentence_start(),
                true,
                context_buffer_.text(),
            };
            if (auto cached = async_reranker_->try_cached_rerank(current_candidates_, req)) {
                current_candidates_ = std::move(*cached);
            } else {
                schedule_async_rerank(ic, gen, current_candidates_, std::move(req), "", true);
            }
        }
    }
    show_candidate_list(ic, fcitx::Text());
}

void LinuxCompleteEngine::show_candidate_list(fcitx::InputContext* ic, const fcitx::Text& preedit) {
    auto& panel = ic->inputPanel();
    // Cap the backing list too: keyboard navigation must not reach hidden items,
    // even when an existing predictor config requests more than three results.
    constexpr std::size_t visible_candidates = 3;
    if (current_candidates_.size() > visible_candidates)
        current_candidates_.resize(visible_candidates);
    if (!current_candidates_.empty()) {
        auto list = std::make_unique<fcitx::CommonCandidateList>();
        list->setPageSize(visible_candidates);
        list->setLayoutHint(fcitx::CandidateLayoutHint::Horizontal);
        list->setCursorIncludeUnselected(false);
        for (const auto& c : current_candidates_)
            list->append<LinuxCompleteCandidate>(this, c);
        list->setGlobalCursorIndex(0);
        panel.setCandidateList(std::move(list));
    }
    panel.setPreedit(preedit);
    panel.setClientPreedit(preedit);
    ic->updatePreedit();
    ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

void LinuxCompleteEngine::clear_state(fcitx::InputContext* ic) {
    ic->inputPanel().reset();
    selected_index_ = -1;
    ic->updatePreedit();
    ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
}

bool LinuxCompleteEngine::is_letter_key(const fcitx::Key& key, std::string& ch) const {
    auto sym = key.sym();
    if ((sym >= FcitxKey_a && sym <= FcitxKey_z) || (sym >= FcitxKey_A && sym <= FcitxKey_Z)) {
        ch = std::string(1, static_cast<char>(sym));
        return true;
    }
    return false;
}

bool LinuxCompleteEngine::is_cursor_jump_key(const fcitx::Key& key) const {
    switch (key.sym()) {
        case FcitxKey_Home:
        case FcitxKey_End:
        case FcitxKey_Page_Up:
        case FcitxKey_Page_Down:
        case FcitxKey_Delete:
        case FcitxKey_Insert:
        case FcitxKey_Left:
        case FcitxKey_Right:
        case FcitxKey_KP_Home:
        case FcitxKey_KP_End:
        case FcitxKey_KP_Page_Up:
        case FcitxKey_KP_Page_Down:
        case FcitxKey_KP_Delete:
        case FcitxKey_KP_Left:
        case FcitxKey_KP_Right:
        case FcitxKey_KP_Up:
        case FcitxKey_KP_Down:
            return true;
        default:
            return false;
    }
}

// ═══════════════════════════════════════════
// Auto-correction (contraction merging)
// ═══════════════════════════════════════════

LinuxCompleteEngine::AutoCorrectResult LinuxCompleteEngine::detect_space_autocorrect() const {
    AutoCorrectResult result;
    if (!predictor_) return result;

    const std::string raw_cur = predictor_->buffer();
    if (predictor_->is_never_autocorrect(raw_cur)) return result;

    const std::string cur = text_utils::to_lower_ascii(raw_cur);
    const std::string prev = text_utils::to_lower_ascii(predictor_->last_word());

    struct ContractionRule { const char* prev; const char* cur; bool merge; const char* replacement; };
    static const ContractionRule rules[] = {
        {nullptr, "dont",  false, "don't"},
        {"i",     "am",    true,  "I'm"},
        {"you",   "are",   true,  "you're"},
        {"we",    "are",   true,  "we're"},
        {"they",  "are",   true,  "they're"},
        {"it",    "is",    true,  "it's"},
    };

    for (const auto& r : rules) {
        if (cur == r.cur && (!r.prev || prev == r.prev)) {
            result.applied = true;
            result.merge_previous_word = r.merge;
            result.replacement = r.replacement;
            return result;
        }
    }

    if (predictor_->config().auto_correct_enabled) {
        if (auto corrected = predictor_->auto_correct(raw_cur)) {
            result.applied = true;
            result.merge_previous_word = false;
            result.replacement = *corrected;
            return result;
        }
    }
    return result;
}

bool LinuxCompleteEngine::apply_space_autocorrect(fcitx::InputContext* ic, bool& swallow_space) {
    swallow_space = false;
    if (!predictor_ || predictor_->buffer().empty()) return false;

    const std::string original = predictor_->buffer();
    const bool sensitive = is_sensitive_field(ic);
    auto correction = detect_space_autocorrect();
    if (!correction.applied) return false;

    if (correction.merge_previous_word) {
        const std::string prev_word = predictor_->last_word();
        const bool can_rewrite =
            ic->capabilityFlags().test(fcitx::CapabilityFlag::SurroundingText) &&
            ic->surroundingText().isValid() &&
            !prev_word.empty();
        if (!can_rewrite) return false;

        const auto del = static_cast<unsigned int>(fcitx::utf8::length(prev_word)) + 1u;
        ic->deleteSurroundingText(-static_cast<int>(del), del);
        ic->commitString(correction.replacement + " ");
        if (!sensitive) {
            context_buffer_.replace_suffix(del, correction.replacement + " ");
            replace_sentence_suffix(del, correction.replacement + " ");
        }
        predictor_->replace_last_committed_and_current(correction.replacement);
        pending_undo_ = {true, ic->uuid(), original, correction.replacement, true, prev_word};
        swallow_space = true;
        return true;
    }

    // In sensitive fields, skip general dictionary autocorrect (allow contraction fixes only?
    // Keep sensitive fields completely free of autocorrect learning/undo persistence.)
    if (sensitive) return false;

    ic->commitString(correction.replacement + " ");
    context_buffer_.append(correction.replacement + " ");
    append_sentence(correction.replacement + " ");
    predictor_->replace_current_word(correction.replacement);
    pending_undo_ = {true, ic->uuid(), original, correction.replacement, false, ""};
    swallow_space = true;
    return true;
}

} // namespace linuxcomplete

FCITX_ADDON_FACTORY(linuxcomplete::LinuxCompleteFactory);
