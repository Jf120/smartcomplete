#include "predictor/context_buffer.h"

#include <iostream>
#include <string>

namespace {

int failures = 0;
#define EXPECT(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL line " << __LINE__ << ": " << (msg) << '\n';    \
            ++failures;                                                        \
        }                                                                      \
    } while (0)

bool is_valid_utf8(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t extra = 0;
        if (c < 0x80) {
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
        } else {
            return false;
        }
        if (i + extra >= s.size()) return false;
        for (std::size_t j = 1; j <= extra; ++j) {
            if ((static_cast<unsigned char>(s[i + j]) & 0xC0) != 0x80) return false;
        }
        i += 1 + extra;
    }
    return true;
}

void test_basic_append_and_with_prefix() {
    linuxcomplete::RollingContextBuffer buf(150);
    EXPECT(buf.text().empty(), "starts empty");
    EXPECT(buf.codepoint_length() == 0, "starts with 0 codepoints");
    EXPECT(buf.max_chars() == 150, "default max_chars is 150");

    buf.append("Hello ");
    buf.append("world ");
    EXPECT(buf.text() == "Hello world ", "appends text");
    EXPECT(buf.with_prefix("to") == "Hello world to", "with_prefix appends without mutating");
    EXPECT(buf.text() == "Hello world ", "with_prefix does not mutate internal text");
    EXPECT(buf.codepoint_length() == 12, "counts ASCII codepoints");
}

void test_rolling_cap_and_word_boundary_trim() {
    linuxcomplete::RollingContextBuffer buf(20);
    buf.append("alpha beta gamma delta epsilon");
    EXPECT(buf.codepoint_length() <= 20, "trimmed to <= max_chars");
    EXPECT(is_valid_utf8(buf.text()), "valid UTF-8 after trim");
    EXPECT(buf.text().find("epsilon") != std::string::npos, "retains tail words");
    EXPECT(buf.text().find("alpha") == std::string::npos, "drops head words");
    EXPECT(buf.text().front() != ' ', "does not start with leading whitespace");
    EXPECT(buf.text() == "gamma delta epsilon", "drops leading whitespace cleanly at word boundary");

    linuxcomplete::RollingContextBuffer mid(22);
    mid.append("alpha beta gamma delta epsilon");
    // Exact 22-char tail would start mid-word at "ta gamma delta epsilon".
    EXPECT(mid.text() == "gamma delta epsilon", "trims partial leading word cleanly");
}

void test_single_long_token_does_not_wipe_buffer() {
    linuxcomplete::RollingContextBuffer buf(10);
    buf.append("supercalifragilistic");
    EXPECT(buf.codepoint_length() == 10, "keeps exact tail when no whitespace exists");
    EXPECT(buf.text() == "agilistic" || buf.text() == "ragilistic", "keeps trailing slice");
    EXPECT(buf.text() == "ragilistic", "exact last 10 chars retained");
}

void test_utf8_spanish_accents_and_pop_char() {
    linuxcomplete::RollingContextBuffer buf(24);
    const std::string sample = "¿Cómo estás mañana? ¡Qué día tan bonito en España, ñandú!";
    buf.append(sample);
    EXPECT(buf.codepoint_length() <= 24, "Spanish UTF-8 text trimmed by codepoints");
    EXPECT(is_valid_utf8(buf.text()), "never cuts inside multi-byte UTF-8 sequence");

    const std::size_t before = buf.codepoint_length();
    buf.pop_char(); // pops '!'
    EXPECT(buf.codepoint_length() == before - 1, "pop_char removes 1 codepoint");
    buf.pop_char(); // pops 'ú' (2-byte UTF-8)
    EXPECT(buf.codepoint_length() == before - 2, "pop_char removes full 2-byte UTF-8 codepoint");
    EXPECT(is_valid_utf8(buf.text()), "remains valid UTF-8 after popping multi-byte char");

    buf.clear();
    EXPECT(buf.text().empty(), "clear empties buffer");
    buf.pop_char();
    EXPECT(buf.text().empty(), "pop_char on empty buffer is safe");
}

void test_replace_suffix() {
    linuxcomplete::RollingContextBuffer buf(150);
    buf.append("I ");
    buf.replace_suffix(2, "I'm ");
    EXPECT(buf.text() == "I'm ", "replaces leading 'I ' with \"I'm \"");

    buf.clear();
    buf.append("Today i ");
    buf.replace_suffix(2, "I'm ");
    EXPECT(buf.text() == "Today I'm ", "replaces mid-sentence 'i ' with \"I'm \"");

    buf.clear();
    buf.append("ab");
    buf.replace_suffix(10, "ok ");
    EXPECT(buf.text() == "ok ", "replace_suffix clamps cleanly when count > length");
}

} // namespace

int main() {
    test_basic_append_and_with_prefix();
    test_rolling_cap_and_word_boundary_trim();
    test_single_long_token_does_not_wipe_buffer();
    test_utf8_spanish_accents_and_pop_char();
    test_replace_suffix();
    if (failures != 0) {
        std::cerr << "RollingContextBuffer tests failed: " << failures << '\n';
        return 1;
    }
    std::cout << "RollingContextBuffer tests passed.\n";
    return 0;
}
