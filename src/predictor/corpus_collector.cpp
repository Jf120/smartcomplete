#include "predictor/corpus_collector.h"
#include "predictor/text_utils.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

namespace linuxcomplete {

namespace {

bool is_alpha_utf8_word(const std::string& tok) {
    int alpha_chars = 0;
    for (std::size_t i = 0; i < tok.size();) {
        const unsigned char c = static_cast<unsigned char>(tok[i]);
        if (c < 0x80) {
            if (std::isalpha(c)) ++alpha_chars;
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < tok.size()) {
            // Latin-1 accented letters (áéíóúüñ, etc.)
            if (c == 0xC3) ++alpha_chars;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            i += std::min<std::size_t>(3, tok.size() - i);
        } else if ((c & 0xF8) == 0xF0) {
            i += std::min<std::size_t>(4, tok.size() - i);
        } else {
            ++i;
        }
    }
    return alpha_chars >= 2 || (tok.size() == 1 && std::isalpha(static_cast<unsigned char>(tok[0])));
}

bool contains_digit_run(const std::string& s, int min_run) {
    int run = 0;
    for (unsigned char c : s) {
        if (std::isdigit(c)) {
            if (++run >= min_run) return true;
        } else {
            run = 0;
        }
    }
    return false;
}

bool contains_secret_like_token(const std::string& s) {
    std::istringstream iss(s);
    std::string tok;
    while (iss >> tok) {
        if (tok.size() >= 24) {
            bool has_alpha = false;
            bool has_digit = false;
            for (unsigned char c : tok) {
                if (std::isalpha(c)) has_alpha = true;
                else if (std::isdigit(c)) has_digit = true;
            }
            if (has_alpha && has_digit) return true;
        }
    }
    return false;
}

} // namespace

CorpusCollector::CorpusCollector(bool enabled, std::string path, std::size_t max_lines)
    : enabled_(enabled), path_(std::move(path)), max_lines_(max_lines) {}

std::optional<std::string> CorpusCollector::scrub_and_validate(const std::string& raw) {
    // Reject control characters (except space/tab).
    std::string collapsed;
    collapsed.reserve(raw.size());
    bool prev_space = true;
    for (unsigned char c : raw) {
        if (c == ' ' || c == '\t') {
            if (!prev_space) {
                collapsed.push_back(' ');
                prev_space = true;
            }
        } else if (c < 0x20 || c == 0x7F) {
            return std::nullopt;
        } else {
            collapsed.push_back(static_cast<char>(c));
            prev_space = false;
        }
    }
    while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();

    if (collapsed.size() < 20) return std::nullopt;

    // Count alphabetic words (require >= 4).
    std::istringstream iss(collapsed);
    std::string tok;
    int word_count = 0;
    while (iss >> tok) {
        if (is_alpha_utf8_word(tok)) ++word_count;
    }
    if (word_count < 4) return std::nullopt;

    // Reject emails, URLs, file paths, secret prefixes, long alphanumeric hashes, and 4+ digit runs.
    if (collapsed.find('@') != std::string::npos) return std::nullopt;
    const std::string low = text_utils::to_lower_ascii(collapsed);
    static const char* kBlockedSubstrings[] = {
        "http://", "https://", "www.", ".com/", ".org/", ".net/",
        "/home/", "/usr/", "/etc/", "~/",
        "sk-", "ghp_", "gho_", "aiza", "bearer ", "xoxb-", "akia",
    };
    for (const char* needle : kBlockedSubstrings) {
        if (low.find(needle) != std::string::npos) return std::nullopt;
    }
    if (contains_digit_run(collapsed, 4)) return std::nullopt;
    if (contains_secret_like_token(collapsed)) return std::nullopt;

    return collapsed;
}

void CorpusCollector::ensure_line_count() {
    if (count_initialized_) return;
    count_initialized_ = true;
    line_count_ = 0;
    if (path_.empty()) return;
    std::ifstream in(path_);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) ++line_count_;
    }
}

bool CorpusCollector::record(const std::string& sentence) {
    if (!enabled_ || path_.empty()) return false;

    auto cleaned = scrub_and_validate(sentence);
    if (!cleaned.has_value()) return false;
    if (*cleaned == last_recorded_) return false;

    ensure_line_count();
    if (max_lines_ > 0 && line_count_ >= max_lines_) return false;

    const std::filesystem::path file_path(path_);
    const auto parent = file_path.parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) return false;
        ::chmod(parent.c_str(), 0700);
    }

    const std::string line = nlohmann::json{{"text", *cleaned}}.dump() + "\n";
    const int fd = ::open(file_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return false;
    ::fchmod(fd, 0600);

    const char* ptr = line.data();
    std::size_t remaining = line.size();
    bool ok = true;
    while (remaining > 0) {
        const ssize_t n = ::write(fd, ptr, remaining);
        if (n <= 0) {
            ok = false;
            break;
        }
        ptr += n;
        remaining -= static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (!ok) return false;

    last_recorded_ = *cleaned;
    ++line_count_;
    return true;
}

} // namespace linuxcomplete
