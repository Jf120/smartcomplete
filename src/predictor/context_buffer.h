#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace linuxcomplete {

// Maintains a rolling window of recently committed text bounded by UTF-8
// codepoint count. Trims on valid codepoint boundaries and avoids leaving a
// choppy partial leading word when a whitespace boundary exists in the first
// half of the retained window.
class RollingContextBuffer {
public:
    explicit RollingContextBuffer(std::size_t max_chars = 150);

    void append(std::string_view text);
    void pop_char();
    void replace_suffix(std::size_t codepoints_to_remove, std::string_view replacement);
    void clear();

    const std::string& text() const { return text_; }
    std::string with_prefix(std::string_view prefix) const;
    std::size_t max_chars() const { return max_chars_; }
    std::size_t codepoint_length() const;

private:
    std::size_t max_chars_;
    std::string text_;

    void trim_to_limit();
};

} // namespace linuxcomplete
