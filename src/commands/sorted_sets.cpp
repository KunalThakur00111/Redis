// Sorted sets: ZADD, ZRANGE, ZPOPMIN, ZUNION, ZSCAN, ...

#include "helpers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Sorted sets (storage::SortedSet, see sorted_set.h)
// ---------------------------------------------------------------------------------

std::string score_reply(double score) {
    return protocol::encode_bulk_string(storage::format_score(score));
}

// Redis's string2d(): a ZADD score or a WEIGHTS value. Rejects a leading space, trailing
// bytes, NaN, and numbers too big or too small for a double ("1e400", "1e-400"), and
// accepts what strtod() reads: "inf", "-inf", "+5", "0x10", ".5".
bool parse_score(const std::string& text, double& value) {
    if (text.empty() || std::isspace(static_cast<unsigned char>(text[0]))) return false;
    errno = 0;
    char* end = nullptr;
    value = std::strtod(text.c_str(), &end);
    if (end != text.c_str() + text.size()) return false;
    if (errno == EINVAL || (errno == ERANGE && (value == HUGE_VAL || value == -HUGE_VAL || value == 0)) ||
        std::isnan(value)) return false;
    return true;
}

/*
One end of a ZRANGEBYSCORE range, without its "(", as Redis's zslParseRange() reads it
(with the fast_float library): no spaces or hex numbers, a leading "+" is fine, an
empty string is 0, and a number out of range becomes inf or 0 instead of an error.
*/
bool parse_range_number(std::string_view text, double& value) {
    value = 0;
    text = text.substr(0, text.find('\0'));// Redis reads it as a C string: a \0 byte ends it
    if (text.empty()) return true;
    std::string_view number = text;
    if (number.front() == '+') {
        number.remove_prefix(1);
        if (number.empty() || number.front() == '-' || number.front() == '+') return false;
    }
    const auto parsed = std::from_chars(number.data(), number.data() + number.size(), value);
    if (parsed.ec == std::errc::invalid_argument || parsed.ptr != number.data() + number.size()) return false;
    if (parsed.ec == std::errc::result_out_of_range) value = std::strtod(std::string(number).c_str(), nullptr);
    return !std::isnan(value);
}

bool parse_score_range(const std::string& min, const std::string& max, SortedSet::ScoreRange& range) {
    std::string_view low = min;
    std::string_view high = max;
    range.min_exclusive = !low.empty() && low.front() == '(';
    range.max_exclusive = !high.empty() && high.front() == '(';
    if (range.min_exclusive) low.remove_prefix(1);
    if (range.max_exclusive) high.remove_prefix(1);
    return parse_range_number(low, range.min) && parse_range_number(high, range.max);
}

// "-", "+", "[value" or "(value" (Redis's zslParseLexRangeItem()).
bool parse_lex_bound(const std::string& text, SortedSet::LexBound& bound) {
    using Kind = SortedSet::LexBound::Kind;
    if (text == "+" || text == "-") {
        bound.kind = text == "+" ? Kind::maximum : Kind::minimum;
        bound.exclusive = true;
        return true;
    }
    if (text.empty() || (text[0] != '(' && text[0] != '[')) return false;
    bound.kind = Kind::value;
    bound.exclusive = text[0] == '(';
    bound.value = text.substr(1);
    return true;
}

bool parse_lex_range(const std::string& min, const std::string& max, SortedSet::LexRange& range) {
    return parse_lex_bound(min, range.min) && parse_lex_bound(max, range.max);
}

constexpr const char* not_score_range_error = "-ERR min or max is not a float\r\n";
constexpr const char* not_lex_range_error = "-ERR min or max not valid string range item\r\n";

// ZADD key [NX | XX] [GT | LT] [CH] [INCR] score member [score member ...], and
// ZINCRBY key increment member (= ZADD key INCR increment member). Same checks, in the
// same order, as Redis's zaddGenericCommand().
std::string zadd_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    bool nx = false;
    bool xx = false;
    bool gt = false;
    bool lt = false;
    bool ch = false;// reply added + updated instead of only added
    const bool zincrby = name == "ZINCRBY";// takes no options
    bool incr = zincrby;
    std::size_t score_index = 2;
    while (!zincrby && score_index < arguments.size()) {
        const std::string option = uppercase_ascii(arguments[score_index]);
        if (option == "NX") nx = true;
        else if (option == "XX") xx = true;
        else if (option == "CH") ch = true;
        else if (option == "INCR") incr = true;
        else if (option == "GT") gt = true;
        else if (option == "LT") lt = true;
        else break;
        score_index++;
    }
    const std::size_t remaining = arguments.size() - score_index;
    if (remaining % 2 != 0 || remaining == 0) return syntax_error;
    const std::size_t pairs = remaining / 2;
    if (nx && xx) return "-ERR XX and NX options at the same time are not compatible\r\n";
    if ((gt && nx) || (lt && nx) || (gt && lt)) {
        return "-ERR GT, LT, and/or NX options at the same time are not compatible\r\n";
    }
    if (incr && pairs > 1) return "-ERR INCR option supports a single increment-element pair\r\n";

    std::vector<double> scores(pairs);// all parsed first: an error changes nothing
    for (std::size_t i = 0; i < pairs; i++) {
        if (!parse_score(arguments[score_index + i * 2], scores[i])) return not_float_error;
    }

    bool wrong_type = false;
    SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::int64_t added = 0;
    std::int64_t updated = 0;
    std::int64_t processed = 0;// pairs not skipped by NX / XX / GT / LT
    double new_score = 0;
    if (zset != nullptr || !xx) {
        if (zset == nullptr) zset = &create_value<SortedSet>(database, arguments[1]);
        for (std::size_t i = 0; i < pairs; i++) {
            const std::string& member = arguments[score_index + 1 + i * 2];
            double score = scores[i];
            if (const ZNode* node = zset->find(member)) {
                if (nx) continue;
                const double current = node->score;
                if (incr) {
                    score += current;
                    if (std::isnan(score)) {// inf + -inf
                        delete_if_empty(database, arguments[1]);
                        return "-ERR resulting score is not a number (NaN)\r\n";
                    }
                }
                if ((lt && score >= current) || (gt && score <= current)) continue;
                new_score = score;
                processed++;
                if (score != current) {
                    zset->set_score(node, score);
                    updated++;
                }
            } else if (!xx) {
                zset->insert(member, score);
                new_score = score;
                added++;
                processed++;
            }
        }
        delete_if_empty(database, arguments[1]);
    }
    if (incr) return processed ? score_reply(new_score) : "$-1\r\n";
    return protocol::encode_integer(ch ? added + updated : added);
}

std::string zrem_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (zset == nullptr) return ":0\r\n";
    std::int64_t deleted = 0;
    for (std::size_t i = 2; i < arguments.size() && !zset->empty(); i++) {
        if (zset->erase(arguments[i])) deleted++;
    }
    delete_if_empty(database, arguments[1]);
    return protocol::encode_integer(deleted);
}

std::string zcard_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    return protocol::encode_integer(zset ? static_cast<std::int64_t>(zset->size()) : 0);
}

std::string zscore_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    const ZNode* node = zset ? zset->find(arguments[2]) : nullptr;
    return node ? score_reply(node->score) : "$-1\r\n";
}

std::string zmscore_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::vector<std::string> scores;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        const ZNode* node = zset ? zset->find(arguments[i]) : nullptr;
        scores.push_back(node ? score_reply(node->score) : "$-1\r\n");
    }
    return protocol::encode_array(scores);
}

// How many members are inside a score or lex range: from the rank of the first one in
// range and the rank of the last one, in O(log n), exactly as Redis computes it. (A lex
// range over members with different scores has no defined answer, Redis documents; the
// last member found can then even come before the first.)
template<class Range>
std::int64_t count_in_range(const SortedSet& zset, const Range& range) {
    const ZNode* first = zset.nth_in_range(range, 0);
    if (first == nullptr) return 0;
    const std::int64_t length = static_cast<std::int64_t>(zset.size());
    std::int64_t count = length - (static_cast<std::int64_t>(zset.rank(first)) - 1);
    if (const ZNode* last = zset.nth_in_range(range, -1)) {
        count -= length - static_cast<std::int64_t>(zset.rank(last));
    }
    return count;
}

// ZCOUNT key min max / ZLEXCOUNT key min max
std::string zcount_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    SortedSet::ScoreRange score_range;
    SortedSet::LexRange lex_range;
    const bool lex = name == "ZLEXCOUNT";
    if (lex ? !parse_lex_range(arguments[2], arguments[3], lex_range)
            : !parse_score_range(arguments[2], arguments[3], score_range)) {
        return lex ? not_lex_range_error : not_score_range_error;
    }
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (zset == nullptr) return ":0\r\n";
    return protocol::encode_integer(lex ? count_in_range(*zset, lex_range) : count_in_range(*zset, score_range));
}

// ZRANK / ZREVRANK key member [WITHSCORE]
std::string zrank_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    if (arguments.size() > 4) return wrong_argument_count(name);
    const bool with_score = arguments.size() == 4;
    if (with_score && uppercase_ascii(arguments[3]) != "WITHSCORE") return syntax_error;
    const char* missing = with_score ? "*-1\r\n" : "$-1\r\n";
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    const ZNode* node = zset ? zset->find(arguments[2]) : nullptr;
    if (node == nullptr) return missing;
    const std::size_t rank = zset->rank(node);// 1-based
    const std::int64_t position = static_cast<std::int64_t>(name == "ZREVRANK" ? zset->size() - rank : rank - 1);
    if (!with_score) return protocol::encode_integer(position);
    return protocol::encode_array({protocol::encode_integer(position), score_reply(node->score)});
}

enum class RangeType { automatic, rank, score, lex };

// What a range compares: the score for a score range, the member for a lex range.
double range_key(const ZNode* node, const SortedSet::ScoreRange&) { return node->score; }
std::string_view range_key(const ZNode* node, const SortedSet::LexRange&) { return node->member; }

/*
ZRANGE, ZRANGESTORE and the older ZREVRANGE, Z[REV]RANGEBYSCORE, Z[REV]RANGEBYLEX: one
function like Redis's zrangeGenericCommand(). `key_index` is the source key's position
(2 for ZRANGESTORE, whose destination comes first). The older commands fix the type
and the direction, so the BYSCORE / BYLEX / REV options are syntax errors for them.
*/
std::string zrange_generic(const std::vector<std::string>& arguments, storage::Database& database,
                           std::size_t key_index, bool store, RangeType type, bool reverse_fixed, bool reverse) {
    const std::string& key = arguments[key_index];
    std::size_t min_index = key_index + 1;
    std::size_t max_index = key_index + 2;
    bool with_scores = false;
    std::int64_t offset = 0;
    std::int64_t limit = -1;// -1: no LIMIT (any negative count means no limit)
    bool limit_given = false;
    for (std::size_t j = key_index + 3; j < arguments.size(); j++) {
        const std::string option = uppercase_ascii(arguments[j]);
        const std::size_t left = arguments.size() - j - 1;
        if (!store && option == "WITHSCORES") {
            with_scores = true;
        } else if (option == "LIMIT" && left >= 2) {
            if (!parse_integer(arguments[j + 1], offset) || !parse_integer(arguments[j + 2], limit)) {
                return not_integer_error;
            }
            limit_given = limit != -1;
            j += 2;
        } else if (!reverse_fixed && option == "REV") {
            reverse_fixed = true;
            reverse = true;
        } else if (type == RangeType::automatic && option == "BYLEX") {
            type = RangeType::lex;
        } else if (type == RangeType::automatic && option == "BYSCORE") {
            type = RangeType::score;
        } else {
            return syntax_error;
        }
    }
    if (type == RangeType::automatic) type = RangeType::rank;
    if (limit_given && type == RangeType::rank) {
        return "-ERR syntax error, LIMIT is only supported in combination with either BYSCORE or BYLEX\r\n";
    }
    if (with_scores && type == RangeType::lex) {
        return "-ERR syntax error, WITHSCORES not supported in combination with BYLEX\r\n";
    }
    if (reverse && type != RangeType::rank) std::swap(min_index, max_index);// given as max min

    std::int64_t start = 0;
    std::int64_t end = 0;
    SortedSet::ScoreRange score_range;
    SortedSet::LexRange lex_range;
    if (type == RangeType::rank) {
        if (!parse_integer(arguments[min_index], start) || !parse_integer(arguments[max_index], end)) {
            return not_integer_error;
        }
    } else if (type == RangeType::score) {
        if (!parse_score_range(arguments[min_index], arguments[max_index], score_range)) return not_score_range_error;
    } else if (!parse_lex_range(arguments[min_index], arguments[max_index], lex_range)) {
        return not_lex_range_error;
    }

    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, key, wrong_type);
    if (wrong_type) return wrong_type_error;

    std::vector<const ZNode*> result;
    if (zset != nullptr && type == RangeType::rank) {
        const std::int64_t length = static_cast<std::int64_t>(zset->size());
        if (start < 0) start += length;
        if (end < 0) end += length;
        if (start < 0) start = 0;
        if (start <= end && start < length) {
            if (end >= length) end = length - 1;
            const ZNode* node = zset->at_rank(static_cast<std::size_t>(reverse ? length - start : start + 1));
            for (std::int64_t i = start; i <= end && node; i++) {
                result.push_back(node);
                node = reverse ? node->previous() : node->next();
            }
        }
    } else if (zset != nullptr) {
        const std::int64_t length = static_cast<std::int64_t>(zset->size());
        if (offset >= 0 && !(offset > 0 && offset >= length)) {
            auto collect = [&](const auto& range) {
                const ZNode* node = zset->nth_in_range(range, reverse ? -offset - 1 : offset);
                for (std::int64_t left = limit; node && left != 0; left--) {
                    if (reverse ? !SortedSet::above_min(range_key(node, range), range)
                                : !SortedSet::below_max(range_key(node, range), range)) break;
                    result.push_back(node);
                    node = reverse ? node->previous() : node->next();
                }
            };
            if (type == RangeType::score) collect(score_range);
            else collect(lex_range);
        }
    }

    if (store) {
        const std::string& destination = arguments[1];
        if (result.empty()) {
            database.find_live(destination);
            database.erase_live(destination);
            return ":0\r\n";
        }
        SortedSet stored;// built before the destination is replaced: it may be the source
        for (const ZNode* node : result) stored.insert(node->member, node->score);
        store_value(database, destination, std::move(stored));
        return protocol::encode_integer(static_cast<std::int64_t>(result.size()));
    }
    std::vector<std::string> items;
    items.reserve(result.size() * (with_scores ? 2 : 1));
    for (const ZNode* node : result) {
        items.push_back(protocol::encode_bulk_string(node->member));
        if (with_scores) items.push_back(score_reply(node->score));
    }
    return protocol::encode_array(items);
}

std::string zrange_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    if (name == "ZRANGE") return zrange_generic(arguments, database, 1, false, RangeType::automatic, false, false);
    if (name == "ZRANGESTORE") return zrange_generic(arguments, database, 2, true, RangeType::automatic, false, false);
    if (name == "ZREVRANGE") return zrange_generic(arguments, database, 1, false, RangeType::rank, true, true);
    if (name == "ZRANGEBYSCORE") return zrange_generic(arguments, database, 1, false, RangeType::score, true, false);
    if (name == "ZREVRANGEBYSCORE") return zrange_generic(arguments, database, 1, false, RangeType::score, true, true);
    if (name == "ZRANGEBYLEX") return zrange_generic(arguments, database, 1, false, RangeType::lex, true, false);
    return zrange_generic(arguments, database, 1, false, RangeType::lex, true, true);// ZREVRANGEBYLEX
}

// ZREMRANGEBYRANK key start stop / ZREMRANGEBYSCORE key min max / ZREMRANGEBYLEX key min max
std::string zremrange_command(const std::string& name, const std::vector<std::string>& arguments,
                              storage::Database& database) {
    std::int64_t start = 0;
    std::int64_t end = 0;
    SortedSet::ScoreRange score_range;
    SortedSet::LexRange lex_range;
    if (name == "ZREMRANGEBYRANK") {
        if (!parse_integer(arguments[2], start) || !parse_integer(arguments[3], end)) return not_integer_error;
    } else if (name == "ZREMRANGEBYSCORE") {
        if (!parse_score_range(arguments[2], arguments[3], score_range)) return not_score_range_error;
    } else if (!parse_lex_range(arguments[2], arguments[3], lex_range)) {
        return not_lex_range_error;
    }
    bool wrong_type = false;
    SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (zset == nullptr) return ":0\r\n";

    std::size_t removed = 0;
    if (name == "ZREMRANGEBYRANK") {
        const std::int64_t length = static_cast<std::int64_t>(zset->size());
        if (start < 0) start += length;
        if (end < 0) end += length;
        if (start < 0) start = 0;
        if (start > end || start >= length) return ":0\r\n";
        if (end >= length) end = length - 1;
        removed = zset->erase_ranks(static_cast<std::size_t>(start + 1), static_cast<std::size_t>(end + 1));
    } else if (name == "ZREMRANGEBYSCORE") {
        removed = zset->erase_range(score_range);
    } else {
        removed = zset->erase_range(lex_range);
    }
    delete_if_empty(database, arguments[1]);
    return protocol::encode_integer(static_cast<std::int64_t>(removed));
}

/*
Pops up to `count` members from the lowest (min) or highest end of the first of `keys`
that exists, like Redis's genericZpopCommand(). Returns false with the WRONGTYPE
reply if that key is not a sorted set; `key` is left empty when no key exists.
*/
bool pop_members(storage::Database& database, const std::vector<std::string>& keys, bool min,
                 std::int64_t count, std::string& key, std::vector<std::pair<std::string, double>>& popped) {
    for (const auto& candidate : keys) {
        bool wrong_type = false;
        SortedSet* zset = find_value<SortedSet>(database, candidate, wrong_type);
        if (wrong_type) return false;
        if (zset == nullptr) continue;
        key = candidate;
        while (count-- > 0 && !zset->empty()) {
            const ZNode* node = min ? zset->first() : zset->last();
            popped.emplace_back(node->member, node->score);
            zset->erase(popped.back().first);
        }
        delete_if_empty(database, candidate);
        return true;
    }
    return true;
}

// ZPOPMIN / ZPOPMAX key [count]: a flat array member, score, member, score...
std::string zpop_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    if (arguments.size() > 3) return syntax_error;
    std::int64_t count = 1;
    if (arguments.size() == 3) {
        const std::string error = parse_ranged(arguments[2], 0, std::numeric_limits<std::int64_t>::max(),
                                               "value is out of range, must be positive", count);
        if (!error.empty()) return error;
    }
    std::string key;
    std::vector<std::pair<std::string, double>> popped;
    if (!pop_members(database, {arguments[1]}, name == "ZPOPMIN", count, key, popped)) return wrong_type_error;
    std::vector<std::string> items;
    for (const auto& [member, score] : popped) {
        items.push_back(protocol::encode_bulk_string(member));
        items.push_back(score_reply(score));
    }
    return protocol::encode_array(items);
}

// ZMPOP numkeys key [key ...] MIN|MAX [COUNT count]: [key, [[member, score], ...]] or null.
std::string zmpop_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::int64_t key_count = 0;
    std::string error = parse_ranged(arguments[1], 1, std::numeric_limits<std::int64_t>::max(),
                                     "numkeys should be greater than 0", key_count);
    if (!error.empty()) return error;
    // MIN|MAX comes right after the keys: argument 2 + numkeys
    if (static_cast<std::uint64_t>(key_count) >= arguments.size() - 2) return syntax_error;
    const std::size_t where_index = 2 + static_cast<std::size_t>(key_count);
    const std::string where = uppercase_ascii(arguments[where_index]);
    if (where != "MIN" && where != "MAX") return syntax_error;
    std::int64_t count = -1;
    for (std::size_t i = where_index + 1; i < arguments.size(); i++) {
        if (count == -1 && uppercase_ascii(arguments[i]) == "COUNT" && i + 1 < arguments.size()) {
            error = parse_ranged(arguments[++i], 1, std::numeric_limits<std::int64_t>::max(),
                                 "count should be greater than 0", count);
            if (!error.empty()) return error;
        } else {
            return syntax_error;
        }
    }
    if (count == -1) count = 1;
    const std::vector<std::string> keys(arguments.begin() + 2, arguments.begin() + static_cast<std::ptrdiff_t>(where_index));
    std::string key;
    std::vector<std::pair<std::string, double>> popped;
    if (!pop_members(database, keys, where == "MIN", count, key, popped)) return wrong_type_error;
    if (key.empty()) return "*-1\r\n";
    std::vector<std::string> pairs;
    for (const auto& [member, score] : popped) {
        pairs.push_back(protocol::encode_array({protocol::encode_bulk_string(member), score_reply(score)}));
    }
    return protocol::encode_array({protocol::encode_bulk_string(key), protocol::encode_array(pairs)});
}

// ZRANDMEMBER key [count [WITHSCORES]]: the same rules as HRANDFIELD.
std::string zrandmember_command(const std::string& name, const std::vector<std::string>& arguments,
                                storage::Database& database) {
    (void)name;
    const std::size_t argument_count = arguments.size();
    std::int64_t count = 0;
    bool with_scores = false;
    if (argument_count >= 3) {
        const std::string error = parse_ranged(arguments[2], -std::numeric_limits<std::int64_t>::max(),
                                               std::numeric_limits<std::int64_t>::max(), nullptr, count);
        if (!error.empty()) return error;
        if (argument_count > 4 || (argument_count == 4 && uppercase_ascii(arguments[3]) != "WITHSCORES")) return syntax_error;
        if (argument_count == 4) {
            with_scores = true;
            if (count < -std::numeric_limits<std::int64_t>::max() / 2 || count > std::numeric_limits<std::int64_t>::max() / 2) {
                return "-ERR value is out of range\r\n";
            }
        }
    }
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (argument_count == 2) {
        if (zset == nullptr) return "$-1\r\n";
        return protocol::encode_bulk_string(std::string(random_element(zset->index(), random_engine()).first));
    }
    if (zset == nullptr || count == 0) return "*0\r\n";
    std::vector<std::string> items;// already encoded
    random_elements(zset->index(), count, items, [&](const auto& entry, std::vector<std::string>& out) {
        out.push_back(protocol::encode_bulk_string(std::string(entry.first)));
        if (with_scores) out.push_back(score_reply(entry.second->score));
    });
    return protocol::encode_array(items);
}

// ZSCAN key cursor [MATCH pattern] [COUNT count]: every match at once, in order, with
// scores (see parse_element_scan()).
std::string zscan_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    if (!valid_cursor(arguments[2])) return "-ERR invalid cursor\r\n";
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (zset == nullptr) return scan_reply({});
    const std::string* pattern = nullptr;
    bool novalues = false;
    const std::string error = parse_element_scan(arguments, false, pattern, novalues);
    if (!error.empty()) return error;
    std::vector<std::string> items;
    for (const ZNode* node = zset->first(); node; node = node->next()) {
        if (pattern && !glob_match(*pattern, node->member)) continue;
        items.push_back(node->member);
        items.push_back(storage::format_score(node->score));
    }
    return scan_reply(items);
}

/*
ZUNION / ZINTER / ZDIFF / ZINTERCARD and the STORE forms, like Redis's
zunionInterDiffGenericCommand(). The inputs may be sorted sets or plain sets (a set
member has score 1). WEIGHTS multiply each input's scores, AGGREGATE says how the
scores of a member found in several inputs combine (SUM, MIN, MAX), and a NaN from
inf * 0 or inf + -inf counts as 0, as in Redis.
*/
enum class ZOperation { set_union, intersection, difference };

// One input of ZUNION / ZINTER / ZDIFF: a sorted set, a set, or a missing key (empty).
struct Source {
    const SortedSet* zset = nullptr;
    const storage::Set* set = nullptr;
    double weight = 1;
    std::size_t size() const { return zset ? zset->size() : set ? set->size() : 0; }
    // the member's score in this input, if it is there
    bool find(std::string_view member, double& score) const {
        if (zset) {
            const ZNode* node = zset->find(member);
            if (node) score = node->score;
            return node != nullptr;
        }
        if (set && set->count(std::string(member))) {
            score = 1;
            return true;
        }
        return false;
    }
    template<class Visit> void each(Visit visit) const {
        if (zset) for (const ZNode* node = zset->first(); node; node = node->next()) visit(std::string_view(node->member), node->score);
        if (set) for (const auto& member : *set) visit(std::string_view(member), 1.0);
    }
};

std::string zset_operation(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database, const std::string* destination,
                           std::size_t numkeys_index, ZOperation operation, bool cardinality_only) {
    std::int64_t key_count = 0;
    if (!parse_integer(arguments[numkeys_index], key_count)) return not_integer_error;
    if (key_count < 1) {
        return "-ERR at least 1 input key is needed for '" + lower_ascii(name) + "' command\r\n";
    }
    if (static_cast<std::uint64_t>(key_count) > arguments.size() - (numkeys_index + 1)) return syntax_error;

    std::vector<Source> sources(static_cast<std::size_t>(key_count));
    std::size_t j = numkeys_index + 1;
    for (auto& source : sources) {// every key is checked before the options, as in Redis
        auto found = database.find_live(arguments[j++]);
        if (found == database.values.end()) continue;
        source.zset = storage::value_if<SortedSet>(found->second.value);
        source.set = storage::value_if<storage::Set>(found->second.value);
        if (!source.zset && !source.set) return wrong_type_error;
    }

    enum class Aggregate { sum, min, max } aggregate = Aggregate::sum;
    bool with_scores = false;
    std::int64_t limit = 0;
    while (j < arguments.size()) {
        const std::string option = uppercase_ascii(arguments[j]);
        const std::size_t remaining = arguments.size() - j;
        if (operation != ZOperation::difference && !cardinality_only &&
            remaining >= sources.size() + 1 && option == "WEIGHTS") {
            j++;
            for (auto& source : sources) {
                if (!parse_score(arguments[j++], source.weight)) return "-ERR weight value is not a float\r\n";
            }
        } else if (operation != ZOperation::difference && !cardinality_only && remaining >= 2 && option == "AGGREGATE") {
            const std::string how = uppercase_ascii(arguments[j + 1]);
            if (how == "SUM") aggregate = Aggregate::sum;
            else if (how == "MIN") aggregate = Aggregate::min;
            else if (how == "MAX") aggregate = Aggregate::max;
            else return syntax_error;
            j += 2;
        } else if (!destination && !cardinality_only && option == "WITHSCORES") {
            with_scores = true;
            j++;
        } else if (cardinality_only && remaining >= 2 && option == "LIMIT") {
            const std::string error = parse_ranged(arguments[j + 1], 0, std::numeric_limits<std::int64_t>::max(),
                                                   "LIMIT can't be negative", limit);
            if (!error.empty()) return error;
            j += 2;
        } else {
            return syntax_error;
        }
    }

    auto combine = [aggregate](double& target, double value) {
        if (aggregate == Aggregate::sum) {
            target += value;
            if (std::isnan(target)) target = 0;
        } else if (aggregate == Aggregate::min) {
            target = value < target ? value : target;
        } else {
            target = value > target ? value : target;
        }
    };
    // Smallest input first (stable, so equal sizes keep their order).
    if (operation != ZOperation::difference) {
        std::stable_sort(sources.begin(), sources.end(),
                         [](const Source& a, const Source& b) { return a.size() < b.size(); });
    }

    std::vector<std::pair<std::string_view, double>> result;
    std::uint64_t cardinality = 0;
    if (operation == ZOperation::intersection) {
        bool stop = false;
        sources[0].each([&](std::string_view member, double score) {
            if (stop) return;
            double total = sources[0].weight * score;
            if (std::isnan(total)) total = 0;
            for (std::size_t i = 1; i < sources.size(); i++) {
                double value = 0;
                if (!sources[i].find(member, value)) return;
                combine(total, value * sources[i].weight);
            }
            if (cardinality_only) {
                cardinality++;
                if (limit && cardinality >= static_cast<std::uint64_t>(limit)) stop = true;
            } else {
                result.emplace_back(member, total);
            }
        });
    } else if (operation == ZOperation::set_union) {
        std::unordered_map<std::string_view, double> totals;
        for (const auto& source : sources) {
            source.each([&](std::string_view member, double score) {
                double value = source.weight * score;
                if (std::isnan(value)) value = 0;
                auto [entry, inserted] = totals.emplace(member, value);
                if (!inserted) combine(entry->second, value);
            });
        }
        result.assign(totals.begin(), totals.end());
    } else {
        sources[0].each([&](std::string_view member, double score) {
            double ignored = 0;
            for (std::size_t i = 1; i < sources.size(); i++) {
                if (sources[i].find(member, ignored)) return;
            }
            result.emplace_back(member, score);
        });
    }
    if (cardinality_only) return protocol::encode_integer(static_cast<std::int64_t>(cardinality));
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return SortedSet::less(a.second, a.first, b.second, b.first);
    });

    if (destination) {
        if (result.empty()) {
            database.find_live(*destination);
            database.erase_live(*destination);
            return ":0\r\n";
        }
        SortedSet stored;// built before the destination is replaced: it may be an input
        for (const auto& [member, score] : result) stored.insert(std::string(member), score);
        store_value(database, *destination, std::move(stored));
        return protocol::encode_integer(static_cast<std::int64_t>(result.size()));
    }
    std::vector<std::string> items;
    items.reserve(result.size() * (with_scores ? 2 : 1));
    for (const auto& [member, score] : result) {
        items.push_back(protocol::encode_bulk_string(std::string(member)));
        if (with_scores) items.push_back(score_reply(score));
    }
    return protocol::encode_array(items);
}

std::string zset_operation_command(const std::string& name, const std::vector<std::string>& arguments,
                                   storage::Database& database) {
    const bool store = name.ends_with("STORE");
    const ZOperation operation = name.starts_with("ZUNION") ? ZOperation::set_union
                               : name.starts_with("ZINTER") ? ZOperation::intersection
                                                            : ZOperation::difference;
    return zset_operation(name, arguments, database, store ? &arguments[1] : nullptr, store ? 2 : 1,
                          operation, name == "ZINTERCARD");
}


}  // namespace commands
