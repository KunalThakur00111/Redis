#include "glob_match.h"

namespace commands {
namespace {

/*
Line-by-line port of Redis's stringmatchlen_impl() (case-sensitive form). Walks pattern
and text together. At a '*' it tries the rest of the pattern at every later position of
the text (recursion). skip_longer: once the rest of the pattern matched nowhere after
a '*', an earlier '*' cannot help either (it would only start the rest even later), so
everything stops at once; this keeps patterns like "*a*a*a*b" fast. nesting stops
abusive patterns (thousands of '*') from overflowing the stack, as in Redis.
*/
bool match_impl(const char* pattern, int pattern_length, const char* text, int text_length,
                bool& skip_longer, int nesting) {
    if (nesting > 1000) return false;

    while (pattern_length && text_length) {
        switch (pattern[0]) {
        case '*':
            while (pattern_length > 1 && pattern[1] == '*') {// "**" is the same as "*"
                pattern++;
                pattern_length--;
            }
            if (pattern_length == 1) return true;// a final '*' matches the rest
            while (text_length) {
                if (match_impl(pattern + 1, pattern_length - 1, text, text_length,
                               skip_longer, nesting + 1)) return true;
                if (skip_longer) return false;
                text++;
                text_length--;
            }
            skip_longer = true;
            return false;
        case '?':
            text++;
            text_length--;
            break;
        case '[': {
            pattern++;
            pattern_length--;
            const bool negated = pattern_length && pattern[0] == '^';
            if (negated) {
                pattern++;
                pattern_length--;
            }
            bool matched = false;
            while (true) {
                if (pattern_length >= 2 && pattern[0] == '\\') {// escaped character
                    pattern++;
                    pattern_length--;
                    if (pattern[0] == text[0]) matched = true;
                } else if (pattern_length == 0) {// no closing ']': Redis stops here
                    pattern--;
                    pattern_length++;
                    break;
                } else if (pattern[0] == ']') {
                    break;
                } else if (pattern_length >= 3 && pattern[1] == '-') {// a range a-z
                    int start = pattern[0];
                    int end = pattern[2];
                    const int ch = text[0];
                    if (start > end) {
                        const int swap = start;
                        start = end;
                        end = swap;
                    }
                    pattern += 2;
                    pattern_length -= 2;
                    if (ch >= start && ch <= end) matched = true;
                } else if (pattern[0] == text[0]) {
                    matched = true;
                }
                pattern++;
                pattern_length--;
            }
            if (negated) matched = !matched;
            if (!matched) return false;
            text++;
            text_length--;
            break;
        }
        case '\\':
            if (pattern_length >= 2) {// the next character is taken literally
                pattern++;
                pattern_length--;
            }
            [[fallthrough]];
        default:
            if (pattern[0] != text[0]) return false;
            text++;
            text_length--;
            break;
        }
        pattern++;
        pattern_length--;
        if (text_length == 0) {
            while (pattern_length && *pattern == '*') {// trailing '*'s match nothing
                pattern++;
                pattern_length--;
            }
            break;
        }
    }
    return pattern_length == 0 && text_length == 0;
}

}  // namespace

bool glob_match(std::string_view pattern, std::string_view text) {
    bool skip_longer = false;
    return match_impl(pattern.data(), static_cast<int>(pattern.size()),
                      text.data(), static_cast<int>(text.size()), skip_longer, 0);
}

}  // namespace commands
