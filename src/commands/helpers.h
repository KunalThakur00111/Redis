#pragma once

// What the command files (strings.cpp, lists.cpp, ...) share: parsing, error replies,
// value lookup. The definitions of the functions declared here are in helpers.cpp.

#include "../storage/database.h"
#include "glob_match.h"
#include "../protocol/resp_writer.h"
#include "../storage/overloaded.h"
#include "../protocol/resp_parser.h"// max_bulk_length, the largest string
#include <cstdint>
#include <string>
#include <optional>
#include <vector>
#include <charconv>
#include <chrono>
#include <limits>
#include <system_error>
#include <variant>
#include <span>
#include <string_view>
#include <unordered_map>
#include <random>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
#include <bit>
#include <cstring>

namespace commands {


constexpr const char* wrong_type_error = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n";
std::string uppercase_ascii(std::string text);
std::string lower_ascii(std::string text);
std::string wrong_argument_count(const std::string& name);
bool arithmetic_parse(const std::string& text);
bool parse_int64(const std::string& text, std::int64_t& value);
// ---------------------------------------------------------------------------------
// Helpers for the string, list, hash and set commands below.
// ---------------------------------------------------------------------------------

using List = std::deque<std::string>;

constexpr const char* not_integer_error = "-ERR value is not an integer or out of range\r\n";
constexpr const char* not_float_error = "-ERR value is not a valid float\r\n";
constexpr const char* syntax_error = "-ERR syntax error\r\n";
constexpr const char* too_big_error = "-ERR string exceeds maximum allowed size (proto-max-bulk-len)\r\n";

bool parse_integer(const std::string& text, std::int64_t& value);
std::string parse_ranged(const std::string& text, std::int64_t min, std::int64_t max, const char* message, std::int64_t& value);
bool parse_long_double(const std::string& text, long double& value);
std::string format_long_double(long double value);
/*
The value of a live key if it holds a T. Returns nullptr if the key is missing, and also
when it holds another type: then wrong_type is set. Uses find_live(), so a key whose
time ran out is deleted here (and its "DEL key" logged before this command, which keeps
replaying the AOF exact, see Database::expired_keys).
*/
template<class T>
T* find_value(storage::Database& database, const std::string& key, bool& wrong_type) {
    wrong_type = false;
    auto found = database.find_live(key);
    if (found == database.values.end()) return nullptr;
    T* value = std::get_if<T>(&found->second.value);
    wrong_type = value == nullptr;
    return value;
}

// A new, empty key of type T (the caller has checked that the key is missing).
template<class T>
T& create_value(storage::Database& database, const std::string& key) {
    auto inserted = database.insert_entry(key, storage::Entry{T{}, std::nullopt});
    return std::get<T>(inserted.first->second.value);
}

void delete_if_empty(storage::Database& database, const std::string& key);
// Replace (or create) `key` with `value`, without an expiry, whatever it held before:
// what SINTERSTORE and friends do with their destination.
template<class T>
void store_value(storage::Database& database, const std::string& key, T value) {
    auto found = database.values.find(key);
    if (found != database.values.end()) database.erase_entry(found);
    database.insert_entry(key, storage::Entry{std::move(value), std::nullopt});
}

template<class Strings>
std::string bulk_array(const Strings& strings) {
    std::vector<std::string> encoded;
    encoded.reserve(strings.size());
    for (const auto& text : strings) encoded.push_back(protocol::encode_bulk_string(text));
    return protocol::encode_array(encoded);
}

std::int64_t now_milliseconds();
std::string expire_deadline(const std::string& text, const std::string& unit, const std::string& command, std::int64_t& deadline);
// A random element of an unordered_set or unordered_map, in O(1) on average: a random
// bucket, then a random element in it. (Nearly fair; Redis's own pick is not exactly
// fair either.) After many deletions most buckets are empty, so after 100 empty buckets
// it falls back to walking to a random position.
template<class Container>
const typename Container::value_type& random_element(const Container& container,
                                                     std::mt19937_64& random) {
    for (int attempt = 0; attempt < 100; attempt++) {
        const std::size_t bucket = random() % container.bucket_count();
        const std::size_t size = container.bucket_size(bucket);
        if (size == 0) continue;
        auto in_bucket = container.begin(bucket);
        std::advance(in_bucket, static_cast<std::ptrdiff_t>(random() % size));
        return *in_bucket;
    }
    auto position = container.begin();
    std::advance(position, static_cast<std::ptrdiff_t>(random() % container.size()));
    return *position;
}

std::mt19937_64& random_engine();
bool valid_cursor(const std::string& text);
std::string parse_element_scan(const std::vector<std::string>& arguments, bool allow_novalues, const std::string*& pattern, bool& novalues);
std::string scan_reply(const std::vector<std::string>& elements);
void log_deadline(storage::Database& database, const std::string& key, bool set, std::int64_t deadline_ms);

// Used by more than one command file:
/*
HRANDFIELD key [count [WITHVALUES]] and SRANDMEMBER key [count], same rules: no count:
one element or nil; count >= 0: that many DIFFERENT elements (all if count >= size);
count < 0: |count| elements, repeats allowed. Shared by both commands through `pick`.
*/
template<class Container, class Emit>
void random_elements(const Container& container, std::int64_t count, std::vector<std::string>& out, Emit emit) {
    auto& random = random_engine();
    if (count < 0) {
        for (std::int64_t i = 0; i < -count; i++) emit(random_element(container, random), out);
    } else if (static_cast<std::uint64_t>(count) >= container.size()) {
        for (const auto& element : container) emit(element, out);
    } else {
        // Few wanted: pick random ones until enough different ones are found.
        // Many wanted: start from all and remove random ones (Redis does the same switch).
        std::vector<const typename Container::value_type*> chosen;
        if (static_cast<std::uint64_t>(count) * 3 <= container.size()) {
            std::unordered_set<const void*> seen;
            while (static_cast<std::int64_t>(chosen.size()) < count) {
                const auto& picked = random_element(container, random);
                if (seen.insert(&picked).second) chosen.push_back(&picked);
            }
        } else {
            for (const auto& element : container) chosen.push_back(&element);
            std::shuffle(chosen.begin(), chosen.end(), random);
            chosen.resize(static_cast<std::size_t>(count));
        }
        for (const auto* element : chosen) emit(*element, out);
    }
}

using storage::SortedSet;
using ZNode = SortedSet::Node;

std::string score_reply(double score);
bool parse_score(const std::string& text, double& value);

}  // namespace commands
