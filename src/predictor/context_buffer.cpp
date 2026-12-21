#include "predictor/context_buffer.h"

#include <algorithm>

namespace linuxcomplete {

namespace {

bool is_continuation_byte(unsigned char c) {
    return (c & 0xC0) == 0x80;
}

bool is_ascii_whitespace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

std::size_t utf8_char_bytes(const std::string& s, std::size_t index) {
    if (index >= s.size()) return 0;
    const unsigned char c = static_cast<unsigned char>(s[index]);
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return std::min<std::size_t>(2, s.size() - index);
    if ((c & 0xF0) == 0xE0) return std::min<std::size_t>(3, s.size() - index);
    if ((c & 0xF8) == 0xF0) return std::min<std::size_t>(4, s.size() - index);
    return 1;
}

std::size_t count_utf8_codepoints(const std::string& s) {
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        i += utf8_char_bytes(s, i);
        ++count;
    }
    return count;
}

std::size_t count_utf8_codepoints_range(const std::string& s, std::size_t begin, std::size_t end) {
    std::size_t count = 0;
    std::size_t i = begin;
    while (i < end && i < s.size()) {
        i += utf8_char_bytes(s, i);
        ++count;
    }
    return count;
}

} // namespace

RollingContextBuffer::RollingContextBuffer(std::size_t max_chars)
    : max_chars_(max_chars) {}

void RollingContextBuffer::append(std::string_view text) {
    if (text.empty()) return;
    if (max_chars_ == 0) {
        text_.clear();
        return;
    }
    text_.append(text.data(), text.size());
    trim_to_limit();
}

void RollingContextBuffer::pop_char() {
    if (text_.empty()) return;
    std::size_t i = text_.size() - 1;
    while (i > 0 && is_continuation_byte(static_cast<unsigned char>(text_[i]))) {
        --i;
    }
    text_.erase(i);
}

void RollingContextBuffer::replace_suffix(std::size_t codepoints_to_remove,
                                          std::string_view replacement) {
    for (std::size_t i = 0; i < codepoints_to_remove && !text_.empty(); ++i) {
        pop_char();
    }
    append(replacement);
}

void RollingContextBuffer::clear() {
    text_.clear();
}

std::string RollingContextBuffer::with_prefix(std::string_view prefix) const {
    if (prefix.empty()) return text_;
    std::string out;
    out.reserve(text_.size() + prefix.size());
    out.append(text_);
    out.append(prefix.data(), prefix.size());
    return out;
}

std::size_t RollingContextBuffer::codepoint_length() const {
    return count_utf8_codepoints(text_);
}

void RollingContextBuffer::trim_to_limit() {
    if (max_chars_ == 0) {
        text_.clear();
        return;
    }

    const std::size_t total = count_utf8_codepoints(text_);
    if (total <= max_chars_) return;

    const std::size_t drop = total - max_chars_;
    std::size_t cut = 0;
    std::size_t last_start = 0;
    for (std::size_t i = 0; i < drop && cut < text_.size(); ++i) {
        last_start = cut;
        cut += utf8_char_bytes(text_, cut);
    }

    if (cut >= text_.size()) {
        text_.clear();
        return;
    }

    // Check whether we sliced right through the middle of a word.
    const bool prev_is_ws =
        (cut > last_start && (cut - last_start == 1) &&
         is_ascii_whitespace(static_cast<unsigned char>(text_[last_start])));
    const bool cur_is_ws =
        is_ascii_whitespace(static_cast<unsigned char>(text_[cut]));

    if (!prev_is_ws && !cur_is_ws) {
        // Advance past the partial leading word and any following whitespace,
        // provided a whitespace boundary exists within the first half of the
        // retained window.
        const std::size_t kept = count_utf8_codepoints_range(text_, cut, text_.size());
        const std::size_t search_limit_cp = std::max<std::size_t>(1, kept / 2);

        std::size_t pos = cut;
        std::size_t seen_cp = 0;
        std::size_t ws_pos = std::string::npos;
        while (pos < text_.size() && seen_cp < search_limit_cp) {
            const std::size_t step = utf8_char_bytes(text_, pos);
            if (step == 1 && is_ascii_whitespace(static_cast<unsigned char>(text_[pos]))) {
                ws_pos = pos;
                break;
            }
            pos += step;
            ++seen_cp;
        }

        if (ws_pos != std::string::npos) {
            cut = ws_pos;
            while (cut < text_.size() &&
                   is_ascii_whitespace(static_cast<unsigned char>(text_[cut]))) {
                ++cut;
            }
        }
    } else if (cur_is_ws) {
        // Drop leading whitespace left right at the boundary.
        while (cut < text_.size() &&
               is_ascii_whitespace(static_cast<unsigned char>(text_[cut]))) {
            ++cut;
        }
    }

    text_.erase(0, cut);
}

} // namespace linuxcomplete
