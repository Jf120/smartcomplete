#pragma once

#include <cstddef>
#include <optional>
#include <string>

namespace linuxcomplete {

// Opt-in, strictly local, PII-scrubbed sentence collector for optional LoRA
// personalization (Phase 5C). Disabled by default; writes mode 0600 JSONL inside
// a mode 0700 directory when explicitly enabled.
class CorpusCollector {
public:
    CorpusCollector() = default;
    CorpusCollector(bool enabled, std::string path, std::size_t max_lines = 50000);

    bool is_enabled() const { return enabled_; }
    const std::string& path() const { return path_; }

    // Scrub, validate, deduplicate, and append one sentence as {"text": "..."}.
    // Returns true only if a line was actually written.
    bool record(const std::string& sentence);

    // Pure validation & PII scrubbing helper (public for unit testing).
    static std::optional<std::string> scrub_and_validate(const std::string& raw);

private:
    bool enabled_ = false;
    std::string path_;
    std::size_t max_lines_ = 50000;
    std::size_t line_count_ = 0;
    bool count_initialized_ = false;
    std::string last_recorded_;

    void ensure_line_count();
};

} // namespace linuxcomplete
