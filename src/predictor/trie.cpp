#include "predictor/trie.h"
#include <algorithm>
#include <queue>
#include <codecvt>
#include <locale>

namespace linuxcomplete {

Trie::Trie() : root_(std::make_unique<TrieNode>()) {}
Trie::~Trie() = default;

std::u32string Trie::to_utf32(const std::string& utf8) {
    std::u32string result;
    size_t i = 0;
    while (i < utf8.size()) {
        char32_t cp;
        unsigned char c = utf8[i];
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if (c < 0xC0) {
            cp = 0xFFFD;  // Invalid
            i += 1;
        } else if (c < 0xE0) {
            cp = c & 0x1F;
            if (i + 1 < utf8.size()) cp = (cp << 6) | (utf8[i+1] & 0x3F);
            i += 2;
        } else if (c < 0xF0) {
            cp = c & 0x0F;
            if (i + 2 < utf8.size()) {
                cp = (cp << 6) | (utf8[i+1] & 0x3F);
                cp = (cp << 6) | (utf8[i+2] & 0x3F);
            }
            i += 3;
        } else {
            cp = c & 0x07;
            if (i + 3 < utf8.size()) {
                cp = (cp << 6) | (utf8[i+1] & 0x3F);
                cp = (cp << 6) | (utf8[i+2] & 0x3F);
                cp = (cp << 6) | (utf8[i+3] & 0x3F);
            }
            i += 4;
        }
        result.push_back(cp);
    }
    return result;
}

void Trie::insert(const std::string& word, int frequency) {
    auto codepoints = to_utf32(word);
    TrieNode* node = root_.get();

    for (char32_t cp : codepoints) {
        // Convert to lowercase for case-insensitive matching
        if (cp >= U'A' && cp <= U'Z') cp += 32;



        if (node->children.find(cp) == node->children.end()) {
            node->children[cp] = std::make_unique<TrieNode>();
        }
        node = node->children[cp].get();
    }

    if (!node->is_word) {
        word_count_++;
        node->frequency = frequency;
    } else {
        // Keep the highest frequency when loading overlapping bilingual lists.
        node->frequency = std::max(node->frequency, frequency);
    }
    node->is_word = true;
    node->word = word;
}

std::vector<Candidate> Trie::search(const std::string& prefix, int max_results) const {
    auto codepoints = to_utf32(prefix);

    auto matching_branches = [](char32_t cp) -> std::vector<char32_t> {
        switch (cp) {
            case U'a': return {U'a', U'\u00E1'};       // a, á
            case U'e': return {U'e', U'\u00E9'};       // e, é
            case U'i': return {U'i', U'\u00ED'};       // i, í
            case U'o': return {U'o', U'\u00F3'};       // o, ó
            case U'u': return {U'u', U'\u00FA', U'\u00FC'}; // u, ú, ü
            case U'n': return {U'n', U'\u00F1'};       // n, ñ
            default:   return {cp};
        }
    };

    std::vector<const TrieNode*> frontier = {root_.get()};
    for (char32_t cp : codepoints) {
        if (cp >= U'A' && cp <= U'Z') cp += 32;
        const auto branches = matching_branches(cp);
        std::vector<const TrieNode*> next_frontier;
        for (const TrieNode* node : frontier) {
            for (char32_t b : branches) {
                auto it = node->children.find(b);
                if (it != node->children.end()) {
                    next_frontier.push_back(it->second.get());
                }
            }
        }
        if (next_frontier.empty()) {
            return {};
        }
        frontier = std::move(next_frontier);
    }

    // Collect words across all matching accent-folded prefix nodes.
    std::vector<Candidate> raw;
    for (const TrieNode* node : frontier) {
        collect_words(node, raw);
    }

    // Deduplicate identical display words, keeping the highest score.
    std::unordered_map<std::string, Candidate> best;
    best.reserve(raw.size());
    for (auto& c : raw) {
        auto it = best.find(c.word);
        if (it == best.end() || c.score > it->second.score) {
            best[c.word] = std::move(c);
        }
    }

    std::vector<Candidate> results;
    results.reserve(best.size());
    for (auto& [_, c] : best) {
        results.push_back(std::move(c));
    }

    // Sort by score (frequency + user_frequency)
    std::sort(results.begin(), results.end());

    // Return top N
    if (results.size() > static_cast<size_t>(max_results)) {
        results.resize(max_results);
    }

    return results;
}

void Trie::collect_words(const TrieNode* node, std::vector<Candidate>& results) const {
    if (!node) return;

    if (node->is_word) {
        results.push_back({
            node->word,
            node->frequency + (node->user_frequency * 10)  // User words get 10x boost
        });
    }

    for (const auto& [cp, child] : node->children) {
        (void)cp;
        collect_words(child.get(), results);
    }
}

bool Trie::contains(const std::string& word) const {
    auto codepoints = to_utf32(word);
    const TrieNode* node = root_.get();

    for (char32_t cp : codepoints) {
        if (cp >= U'A' && cp <= U'Z') cp += 32;


        auto it = node->children.find(cp);
        if (it == node->children.end()) return false;
        node = it->second.get();
    }

    return node->is_word;
}

void Trie::boost(const std::string& word, int amount) {
    auto codepoints = to_utf32(word);
    TrieNode* node = root_.get();

    for (char32_t cp : codepoints) {
        if (cp >= U'A' && cp <= U'Z') cp += 32;


        auto it = node->children.find(cp);
        if (it == node->children.end()) return;
        node = it->second.get();
    }

    if (node->is_word) {
        node->user_frequency += amount;
    }
}

size_t Trie::size() const {
    return word_count_;
}

} // namespace linuxcomplete
