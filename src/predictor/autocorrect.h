#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace linuxcomplete {

// Fast, conservative, bilingual (EN/ES) automatic spell & accent corrector.
// Uses QWERTY-weighted Damerau-Levenshtein distance over length-bucketed
// high-frequency dictionary entries plus unambiguous accent restoration.
class AutoCorrector {
public:
    using BigramBonusFn = std::function<double(const std::string& candidate)>;

    AutoCorrector() = default;

    // Register a valid dictionary or user word with its calibrated frequency.
    // Call finalize() after bulk-loading dictionaries.
    void add_word(const std::string& word, int frequency);

    // Rebuild length buckets and unambiguous accent map from registered words.
    void finalize();

    // Clear all dictionary words (does not clear never_autocorrect_).
    void clear_words();

    // Return true if the exact lowercase word is known valid (EN/ES/user).
    bool is_valid_word(const std::string& word) const;

    // Suggest an automatic correction (or unambiguous accent restoration).
    // Returns std::nullopt when the word is valid, unsafe to touch, or ambiguous.
    std::optional<std::string> suggest(const std::string& word,
                                       const BigramBonusFn& bigram_bonus = nullptr) const;

    // Weighted QWERTY Damerau-Levenshtein distance (public for testing/tuning).
    static double qwerty_damerau_levenshtein(const std::u32string& a,
                                             const std::u32string& b,
                                             double max_dist = 10.0);

    // Persistence for user-rejected autocorrections ("never autocorrect" list).
    void add_never_autocorrect(const std::string& word);
    bool is_never_autocorrect(const std::string& word) const;
    bool load_never_autocorrect(const std::string& path);
    bool save_never_autocorrect(const std::string& path) const;

    std::size_t valid_word_count() const { return valid_words_.size(); }
    std::size_t indexed_candidate_count() const { return indexed_count_; }
    std::size_t accent_map_size() const { return unambiguous_accents_.size(); }

private:
    struct Entry {
        std::string word;
        std::u32string codepoints;
        int freq = 0;
    };

    std::unordered_map<std::string, int> valid_words_;
    std::unordered_map<std::string, std::pair<std::string, int>> unambiguous_accents_;
    std::unordered_map<std::size_t, std::vector<Entry>> buckets_;
    std::unordered_set<std::string> never_autocorrect_;
    std::size_t indexed_count_ = 0;

    static std::string to_lower_utf8(const std::string& s);
    static std::u32string to_utf32(const std::string& utf8);
    static bool is_safe_candidate_input(const std::string& word, const std::u32string& cp);
    static bool is_ambiguous_accent_ascii(const std::string& folded);
    static bool is_qwerty_adjacent(char32_t a, char32_t b);
    static bool is_same_base_letter(char32_t a, char32_t b);
    static char32_t fold_cp(char32_t cp);
};

} // namespace linuxcomplete
