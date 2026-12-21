#include "predictor/autocorrect.h"
#include "predictor/text_utils.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

namespace linuxcomplete {

namespace {

constexpr int kMinBucketFreq = 60;
constexpr std::size_t kMaxIndexedWords = 45000;
constexpr int kOverrideLowFreqCeiling = 5;
constexpr int kOverrideMinAccentedFreq = 1000;

std::string encode_utf32_lower(char32_t cp) {
    // Lowercase ASCII and Spanish Latin-1 letters.
    if (cp >= U'A' && cp <= U'Z') cp += 32;
    else if (cp == 0x00C1) cp = 0x00E1; // Á -> á
    else if (cp == 0x00C9) cp = 0x00E9; // É -> é
    else if (cp == 0x00CD) cp = 0x00ED; // Í -> í
    else if (cp == 0x00D3) cp = 0x00F3; // Ó -> ó
    else if (cp == 0x00DA) cp = 0x00FA; // Ú -> ú
    else if (cp == 0x00DC) cp = 0x00FC; // Ü -> ü
    else if (cp == 0x00D1) cp = 0x00F1; // Ñ -> ñ

    std::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

bool is_ascii_upper(char32_t cp) {
    return cp >= U'A' && cp <= U'Z';
}

bool is_spanish_upper(char32_t cp) {
    return cp == 0x00C1 || cp == 0x00C9 || cp == 0x00CD || cp == 0x00D3 ||
           cp == 0x00DA || cp == 0x00DC || cp == 0x00D1;
}

bool is_upper_letter(char32_t cp) {
    return is_ascii_upper(cp) || is_spanish_upper(cp);
}

bool is_lower_letter(char32_t cp) {
    return (cp >= U'a' && cp <= U'z') ||
           cp == 0x00E1 || cp == 0x00E9 || cp == 0x00ED || cp == 0x00F3 ||
           cp == 0x00FA || cp == 0x00FC || cp == 0x00F1;
}

bool is_alpha_letter(char32_t cp) {
    return is_upper_letter(cp) || is_lower_letter(cp);
}

const std::unordered_map<char32_t, std::pair<int, int>>& qwerty_coords() {
    static const std::unordered_map<char32_t, std::pair<int, int>> coords = {
        {U'q', {0, 0}}, {U'w', {0, 1}}, {U'e', {0, 2}}, {U'r', {0, 3}}, {U't', {0, 4}},
        {U'y', {0, 5}}, {U'u', {0, 6}}, {U'i', {0, 7}}, {U'o', {0, 8}}, {U'p', {0, 9}},
        {U'a', {1, 0}}, {U's', {1, 1}}, {U'd', {1, 2}}, {U'f', {1, 3}}, {U'g', {1, 4}},
        {U'h', {1, 5}}, {U'j', {1, 6}}, {U'k', {1, 7}}, {U'l', {1, 8}},
        {U'z', {2, 0}}, {U'x', {2, 1}}, {U'c', {2, 2}}, {U'v', {2, 3}}, {U'b', {2, 4}},
        {U'n', {2, 5}}, {U'm', {2, 6}},
    };
    return coords;
}

} // namespace

std::u32string AutoCorrector::to_utf32(const std::string& utf8) {
    std::u32string out;
    out.reserve(utf8.size());
    for (std::size_t i = 0; i < utf8.size();) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        char32_t cp = 0;
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = (static_cast<char32_t>(c & 0x1F) << 6) |
                 static_cast<char32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = (static_cast<char32_t>(c & 0x0F) << 12) |
                 (static_cast<char32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6) |
                 static_cast<char32_t>(static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
            cp = (static_cast<char32_t>(c & 0x07) << 18) |
                 (static_cast<char32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 12) |
                 (static_cast<char32_t>(static_cast<unsigned char>(utf8[i + 2]) & 0x3F) << 6) |
                 static_cast<char32_t>(static_cast<unsigned char>(utf8[i + 3]) & 0x3F);
            i += 4;
        } else {
            i += 1;
            continue;
        }
        out.push_back(cp);
    }
    return out;
}

std::string AutoCorrector::to_lower_utf8(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char32_t cp : to_utf32(s)) {
        out += encode_utf32_lower(cp);
    }
    return out;
}

char32_t AutoCorrector::fold_cp(char32_t cp) {
    if (cp >= U'A' && cp <= U'Z') cp += 32;
    switch (cp) {
        case 0x00C1: case 0x00E1: return U'a';
        case 0x00C9: case 0x00E9: return U'e';
        case 0x00CD: case 0x00ED: return U'i';
        case 0x00D3: case 0x00F3: return U'o';
        case 0x00DA: case 0x00FA: case 0x00DC: case 0x00FC: return U'u';
        case 0x00D1: case 0x00F1: return U'n';
        default: return cp;
    }
}

bool AutoCorrector::is_same_base_letter(char32_t a, char32_t b) {
    return a != b && fold_cp(a) == fold_cp(b);
}

bool AutoCorrector::is_qwerty_adjacent(char32_t a, char32_t b) {
    const auto& coords = qwerty_coords();
    const auto ita = coords.find(fold_cp(a));
    const auto itb = coords.find(fold_cp(b));
    if (ita == coords.end() || itb == coords.end()) return false;
    const int dr = std::abs(ita->second.first - itb->second.first);
    const int dc = std::abs(ita->second.second - itb->second.second);
    return dr <= 1 && dc <= 1 && (dr + dc > 0);
}

bool AutoCorrector::is_ambiguous_accent_ascii(const std::string& folded) {
    static const std::unordered_set<std::string> ambiguous = {
        "esta", "estas", "este", "estos", "si", "mas", "como", "que", "solo",
        "tu", "el", "mi", "se", "de", "te", "para", "paso", "peso", "hablo",
        "ano", "papa", "mama", "bebe", "aun", "cual", "quien", "donde",
        "cuando", "cuanto", "porque", "ese", "eso", "estes", "esten",
        "cambio", "camino", "dejo", "espero", "estudio", "intento", "juego",
        "llamo", "llego", "miro", "necesito", "odio", "pago", "termino",
        "trabajo", "ayudo", "tome", "pase", "deje", "lleve", "seria", "sabia",
        "haria", "canto", "corte", "curo", "entro", "fallo", "gasto", "gusto",
        "hacia", "limpio", "lleno", "logro", "mando", "marco", "mato", "nego",
        "noto", "ocupe", "olvido", "opino", "paro", "parto", "pego", "pido",
        "piso", "plano", "porto", "presto", "probo", "quito", "reglo", "resto",
        "rogo", "saco", "salgo", "salvo", "sigo", "soplo", "sumo", "tardo",
        "tiro", "toco", "tomo", "trato", "vendo", "visto", "vivo", "voto",
    };
    return ambiguous.count(folded) > 0;
}

bool AutoCorrector::is_safe_candidate_input(const std::string& /*word*/, const std::u32string& cp) {
    if (cp.size() < 3 || cp.size() > 24) return false;

    std::size_t upper_count = 0;
    bool upper_after_first = false;
    for (std::size_t i = 0; i < cp.size(); ++i) {
        if (!is_alpha_letter(cp[i])) return false; // digits, _, /, ., @, -, '
        if (is_upper_letter(cp[i])) {
            ++upper_count;
            if (i > 0) upper_after_first = true;
        }
    }

    // Never autocorrect ALL-CAPS acronyms (API, NPU) or mixedCase identifiers (camelCase).
    if (upper_count == cp.size()) return false;
    if (upper_after_first) return false;
    return true;
}

void AutoCorrector::clear_words() {
    valid_words_.clear();
    unambiguous_accents_.clear();
    buckets_.clear();
    indexed_count_ = 0;
}

void AutoCorrector::add_word(const std::string& word, int frequency) {
    if (word.empty()) return;
    const std::string lower = to_lower_utf8(word);
    auto it = valid_words_.find(lower);
    if (it == valid_words_.end()) {
        valid_words_[lower] = std::max(1, frequency);
    } else {
        it->second = std::max(it->second, frequency);
    }
}

void AutoCorrector::finalize() {
    unambiguous_accents_.clear();
    buckets_.clear();
    indexed_count_ = 0;

    std::vector<std::pair<std::string, int>> ranked;
    ranked.reserve(valid_words_.size());

    for (const auto& [word, freq] : valid_words_) {
        const std::u32string cp = to_utf32(word);
        if (cp.size() < 2 || cp.size() > 26) continue;

        bool all_alpha = true;
        for (char32_t ch : cp) {
            if (!is_alpha_letter(ch)) {
                all_alpha = false;
                break;
            }
        }
        if (!all_alpha) continue;

        // Build unambiguous accent restoration map.
        const std::string folded = text_utils::fold_for_matching(word);
        if (folded != word && !is_ambiguous_accent_ascii(folded)) {
            auto vit = valid_words_.find(folded);
            const bool folded_absent = (vit == valid_words_.end());
            const bool rare_loanword_override =
                !folded_absent && vit->second <= kOverrideLowFreqCeiling && freq >= kOverrideMinAccentedFreq;
            if (folded_absent || rare_loanword_override) {
                auto& slot = unambiguous_accents_[folded];
                if (slot.first.empty() || freq > slot.second) {
                    slot = {word, freq};
                }
            }
        }

        if (freq >= kMinBucketFreq && cp.size() >= 3) {
            ranked.emplace_back(word, freq);
        }
    }

    if (ranked.size() > kMaxIndexedWords) {
        std::partial_sort(
            ranked.begin(),
            ranked.begin() + static_cast<std::ptrdiff_t>(kMaxIndexedWords),
            ranked.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
        ranked.resize(kMaxIndexedWords);
    }

    for (const auto& [word, freq] : ranked) {
        std::u32string cp = to_utf32(word);
        const std::size_t len = cp.size();
        buckets_[len].push_back({word, std::move(cp), freq});
        ++indexed_count_;
    }

    for (auto& [_, list] : buckets_) {
        std::sort(list.begin(), list.end(),
                  [](const Entry& a, const Entry& b) { return a.freq > b.freq; });
    }
}

bool AutoCorrector::is_valid_word(const std::string& word) const {
    return valid_words_.count(to_lower_utf8(word)) > 0;
}

double AutoCorrector::qwerty_damerau_levenshtein(const std::u32string& a,
                                                 const std::u32string& b,
                                                 double max_dist) {
    const std::size_t n = a.size();
    const std::size_t m = b.size();
    if (n == 0) return static_cast<double>(m);
    if (m == 0) return static_cast<double>(n);

    constexpr double kInf = 1e9;
    std::vector<double> prev2(m + 1, kInf);
    std::vector<double> prev(m + 1, 0.0);
    std::vector<double> curr(m + 1, 0.0);

    for (std::size_t j = 1; j <= m; ++j) {
        const bool doubled = (j >= 2 && b[j - 1] == b[j - 2]);
        prev[j] = prev[j - 1] + (doubled ? 0.55 : 1.0);
    }

    for (std::size_t i = 1; i <= n; ++i) {
        const bool del_doubled = (i >= 2 && a[i - 1] == a[i - 2]);
        curr[0] = prev[0] + (del_doubled ? 0.55 : 1.0);
        double row_min = curr[0];

        for (std::size_t j = 1; j <= m; ++j) {
            const double ins_cost = (j >= 2 && b[j - 1] == b[j - 2]) ? 0.55 : 1.0;
            const double del_cost = del_doubled ? 0.55 : 1.0;

            double sub_cost = 0.0;
            if (a[i - 1] != b[j - 1]) {
                if (is_same_base_letter(a[i - 1], b[j - 1])) {
                    sub_cost = 0.15;
                } else if (is_qwerty_adjacent(a[i - 1], b[j - 1])) {
                    sub_cost = 0.65;
                } else {
                    sub_cost = 1.0;
                }
            }

            double best = std::min({
                prev[j] + del_cost,
                curr[j - 1] + ins_cost,
                prev[j - 1] + sub_cost,
            });

            if (i >= 2 && j >= 2 &&
                a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] &&
                a[i - 1] != a[i - 2]) {
                best = std::min(best, prev2[j - 2] + 0.75);
            }

            curr[j] = best;
            if (best < row_min) row_min = best;
        }

        if (row_min > max_dist) return max_dist + 1.0;

        prev2.swap(prev);
        prev.swap(curr);
    }

    return prev[m];
}

std::optional<std::string> AutoCorrector::suggest(const std::string& word,
                                                  const BigramBonusFn& bigram_bonus) const {
    if (word.empty()) return std::nullopt;
    const std::u32string raw_cp = to_utf32(word);
    if (!is_safe_candidate_input(word, raw_cp)) return std::nullopt;

    const std::string lower = to_lower_utf8(word);
    if (never_autocorrect_.count(lower) > 0) return std::nullopt;

    const auto vit = valid_words_.find(lower);
    const int valid_freq = (vit != valid_words_.end()) ? vit->second : 0;

    // 1. Exact unambiguous accent restoration (also overrides rare freq<=5 loanword duplicates like "manana").
    if (valid_freq <= kOverrideLowFreqCeiling) {
        const std::string folded = text_utils::fold_for_matching(lower);
        const auto ait = unambiguous_accents_.find(folded);
        if (ait != unambiguous_accents_.end() && ait->second.first != lower) {
            return text_utils::match_case_to_buffer(word, ait->second.first);
        }
    }

    // 2. Never touch words that are already valid in EN, ES, or user dict.
    if (vit != valid_words_.end()) return std::nullopt;

    // 3. Bucketed QWERTY-weighted Damerau-Levenshtein search.
    const std::u32string lower_cp = to_utf32(lower);
    const std::size_t len = lower_cp.size();

    double max_dist = 1.0;
    std::size_t min_len = (len > 1) ? len - 1 : 1;
    std::size_t max_len = len + 1;
    if (len == 5) {
        max_dist = 1.35;
    } else if (len >= 6) {
        max_dist = 1.85;
        max_len = len + 2;
    }

    std::string best_word;
    double best_score = -std::numeric_limits<double>::infinity();
    double second_score = -std::numeric_limits<double>::infinity();
    double best_dist = max_dist + 1.0;
    int best_freq = 0;

    for (std::size_t blen = min_len; blen <= max_len; ++blen) {
        const auto bit = buckets_.find(blen);
        if (bit == buckets_.end()) continue;

        for (const auto& entry : bit->second) {
            const double dist = qwerty_damerau_levenshtein(lower_cp, entry.codepoints, max_dist);
            if (dist > max_dist || dist <= 0.0) continue;

            const double bg = bigram_bonus ? bigram_bonus(entry.word) : 0.0;
            const double score = std::log1p(static_cast<double>(entry.freq)) * 1.35 + bg - dist * 5.0;

            if (score > best_score) {
                second_score = best_score;
                best_score = score;
                best_word = entry.word;
                best_dist = dist;
                best_freq = entry.freq;
            } else if (score > second_score) {
                second_score = score;
            }
        }
    }

    if (best_word.empty() || best_score < 2.2) return std::nullopt;

    if (best_dist <= 0.80) {
        if (best_freq < 100) return std::nullopt;
    } else {
        if (best_freq < 120) return std::nullopt;
        const bool has_runner_up = std::isfinite(second_score);
        if (has_runner_up && (best_score - second_score) < 0.45) return std::nullopt;
    }

    return text_utils::match_case_to_buffer(word, best_word);
}

void AutoCorrector::add_never_autocorrect(const std::string& word) {
    if (word.empty()) return;
    never_autocorrect_.insert(to_lower_utf8(word));
}

bool AutoCorrector::is_never_autocorrect(const std::string& word) const {
    if (word.empty()) return false;
    return never_autocorrect_.count(to_lower_utf8(word)) > 0;
}

bool AutoCorrector::load_never_autocorrect(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) return false;
    std::string line;
    while (std::getline(file, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') continue;
        never_autocorrect_.insert(to_lower_utf8(line));
    }
    return true;
}

bool AutoCorrector::save_never_autocorrect(const std::string& path) const {
    if (path.empty()) return false;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent);
    }
    std::ofstream file(path);
    if (!file.is_open()) return false;

    std::vector<std::string> sorted(never_autocorrect_.begin(), never_autocorrect_.end());
    std::sort(sorted.begin(), sorted.end());
    for (const auto& w : sorted) {
        file << w << "\n";
    }
    return true;
}

} // namespace linuxcomplete
