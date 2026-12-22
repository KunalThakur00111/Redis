#include "command_handler.h"
#include "command_table.h"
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

namespace commands {
namespace {

constexpr const char* wrong_type_error = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n";
std::string uppercase_ascii(std::string text) {
    for (char& ch : text) {
        if (ch >= 'a' && ch <= 'z') {
            ch = static_cast<char>(ch - 'a' + 'A');
        }
    }
    return text;
}

std::string lower_ascii(std::string text){
    for (char& ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return text;
}

std::string wrong_argument_count(const std::string& name) {
    return "-ERR wrong number of arguments for '" + lower_ascii(name) + "' command\r\n";
}

bool arithmetic_parse(const std::string& text){
    if(text.empty()) return false;
    if(text.size() == 1 && text[0] == '0') return true;
    if((text[0]>='1' && text[0]<='9')) return true;

    if(text.size() == 1 && text[0] == '-') return false;
    if(text.size() > 1 && text[0] == '-' && text[1]>='1' && text[1] <= '9') return true;

    return false;
}

bool parse_int64(const std::string& text, std::int64_t& value) {
    const char* first = text.data();
    const char* last = first + text.size();

    if (first == last) return false;
    if (*first == '+') {
        first++;
        if (first == last || *first < '0' || *first > '9') return false;
    }

    const auto result = std::from_chars(first, last, value);// it accepts '-' but not '+' that's why we handle that ourselves

    return result.ec == std::errc{} /*an error code; a default value (std::errc{}) means no conversion error.*/
                        && result.ptr == last; // where parsing stops;
}

// ---------------------------------------------------------------------------------
// Helpers for the string, list, hash and set commands below.
// ---------------------------------------------------------------------------------

using List = std::deque<std::string>;

constexpr const char* not_integer_error = "-ERR value is not an integer or out of range\r\n";
constexpr const char* not_float_error = "-ERR value is not a valid float\r\n";
constexpr const char* syntax_error = "-ERR syntax error\r\n";
constexpr const char* too_big_error = "-ERR string exceeds maximum allowed size (proto-max-bulk-len)\r\n";

// An integer argument, exactly as strict as Redis's string2ll(): no "+5", "05", "-0" or
// spaces.
bool parse_integer(const std::string& text, std::int64_t& value) {
    return arithmetic_parse(text) && parse_int64(text, value);
}

/*
Redis's getRangeLongFromObjectOrReply(): an integer between min and max. Returns "" when
it is fine, otherwise the error reply. With a message, Redis uses it for both problems
(not a number, out of range); without one it has two standard replies.
*/
std::string parse_ranged(const std::string& text, std::int64_t min, std::int64_t max,
                         const char* message, std::int64_t& value) {
    if (!parse_integer(text, value)) {
        return message ? "-ERR " + std::string(message) + "\r\n" : std::string(not_integer_error);
    }
    if (value < min || value > max) {
        if (message) return "-ERR " + std::string(message) + "\r\n";
        return "-ERR value is out of range, value must between " + std::to_string(min) +
               " and " + std::to_string(max) + "\r\n";
    }
    return "";
}

// Redis's string2ld(): a long double, rejecting spaces, trailing bytes and NaN.
bool parse_long_double(const std::string& text, long double& value) {
    if (text.empty() || text.size() >= 5 * 1024) return false;
    if (std::isspace(static_cast<unsigned char>(text[0]))) return false;
    errno = 0;
    char* end = nullptr;
    value = std::strtold(text.c_str(), &end);
    if (end != text.c_str() + text.size()) return false;// also catches a \0 inside
    if ((errno == ERANGE && (value == HUGE_VALL || value == -HUGE_VALL ||
                             std::fpclassify(value) == FP_ZERO)) ||
        errno == EINVAL || std::isnan(value)) return false;
    return true;
}

// Redis's ld2string(..., LD_STR_HUMAN): 17 decimals, trailing zeros removed, "-0" -> "0".
std::string format_long_double(long double value) {
    if (std::isinf(value)) return value > 0 ? "inf" : "-inf";
    char buffer[5 * 1024 + 64];// the largest long double has about 4950 digits
    const int length = std::snprintf(buffer, sizeof(buffer), "%.17Lf", value);
    std::string text(buffer, static_cast<std::size_t>(length));
    if (text.find('.') != std::string::npos) {
        while (text.back() == '0') text.pop_back();
        if (text.back() == '.') text.pop_back();
    }
    if (text == "-0") text = "0";
    return text;
}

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

// Redis never keeps an empty list, hash or set: the key goes with its last element.
void delete_if_empty(storage::Database& database, const std::string& key) {
    auto found = database.values.find(key);
    if (found == database.values.end()) return;
    const bool empty = std::visit(storage::overloaded{
        [](const std::string&) { return false; },
        [](const List& list) { return list.empty(); },
        [](const storage::Hash& hash) { return hash.empty(); },
        [](const storage::Set& set) { return set.empty(); },
        [](const storage::SortedSet& zset) { return zset.empty(); },
    }, found->second.value);
    if (empty) database.erase_entry(found);
}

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

std::int64_t now_milliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

/*
The number after EX / PX / EXAT / PXAT as an absolute deadline in milliseconds, like
Redis's getExpireMillisecondsOrReply(). Returns "" or the error reply, which names the
command ("invalid expire time in 'set' command").
*/
std::string expire_deadline(const std::string& text, const std::string& unit,
                            const std::string& command, std::int64_t& deadline) {
    std::int64_t milliseconds = 0;
    if (!parse_integer(text, milliseconds)) return not_integer_error;
    const std::string invalid = "-ERR invalid expire time in '" + command + "' command\r\n";
    const bool seconds = unit == "EX" || unit == "EXAT";
    if (milliseconds <= 0 ||
        (seconds && milliseconds > std::numeric_limits<std::int64_t>::max() / 1000)) return invalid;
    if (seconds) milliseconds *= 1000;
    if (unit == "EX" || unit == "PX") {// relative: add the current time
        const std::int64_t now = now_milliseconds();
        if (milliseconds > std::numeric_limits<std::int64_t>::max() - now) return invalid;
        milliseconds += now;
    }
    deadline = milliseconds;
    return "";
}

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

std::mt19937_64& random_engine() {
    static std::mt19937_64 engine{std::random_device{}()};// commands run one at a time
    return engine;
}

/*
Parses "cursor [MATCH pattern] [COUNT count] [NOVALUES]" of SSCAN and HSCAN, with the
same checks and errors as SCAN. They reply with ALL matching elements at once and cursor
0: COUNT is only a hint in Redis too (it does the same for small sets and hashes), and a
single step trivially keeps SCAN's promise even though unordered_set reorders itself
when it grows. The price: one call on a huge set or hash takes long, like SMEMBERS.
*/
bool valid_cursor(const std::string& text) {
    std::uint64_t cursor = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), cursor);
    return !text.empty() && parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

// Redis's order: the cursor is checked first, then the key is looked up (a missing key
// replies an empty scan, a wrong type WRONGTYPE), and only then the options.
std::string parse_element_scan(const std::vector<std::string>& arguments, bool allow_novalues,
                               const std::string*& pattern, bool& novalues) {
    for (std::size_t i = 3; i < arguments.size(); i++) {
        const std::string option = uppercase_ascii(arguments[i]);
        const bool more = i + 1 < arguments.size();
        if (option == "MATCH" && more) {
            pattern = &arguments[++i];
            if (*pattern == "*") pattern = nullptr;// matches everything, even "" (as in Redis)
        } else if (option == "COUNT" && more) {
            std::int64_t count = 0;
            if (!parse_integer(arguments[++i], count)) return not_integer_error;
            if (count < 1) return syntax_error;
        } else if (option == "NOVALUES") {
            if (!allow_novalues) return "-ERR NOVALUES option can only be used in HSCAN\r\n";
            novalues = true;
        } else {
            return syntax_error;
        }
    }
    return "";
}

std::string scan_reply(const std::vector<std::string>& elements) {
    return protocol::encode_array({protocol::encode_bulk_string("0"), bulk_array(elements)});
}

std::string ping_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count == 1) return "+PONG\r\n";
    if (count == 2) return protocol::encode_bulk_string(arguments[1]);
    return wrong_argument_count(name);
}

std::string echo_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);
    return protocol::encode_bulk_string(arguments[1]);
}

std::string set_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    // SET key value [NX | XX] [GET] [EX s | PX ms | EXAT ts | PXAT ms-ts | KEEPTTL],
    // options in any order, with the same rules as Redis's
    // parseExtendedStringArgumentsOrReply().
    const std::size_t count = arguments.size();
    bool nx = false;// "NX" writes only when key don't exits, "XX" writes only when it exits
    bool xx = false;
    bool get = false;// reply with the old value instead of OK
    bool keep_ttl = false;// keep the key's current expiry (otherwise SET removes it)
    std::string unit;// EX, PX, EXAT or PXAT: SET mykey hello EX 5 expires it after 5 seconds
    const std::string* expire = nullptr;
    for (std::size_t i = 3; i < count; i++) {
        const std::string option = uppercase_ascii(arguments[i]);
        const bool more = i + 1 < count;
        if (option == "NX" && !xx) nx = true;
        else if (option == "XX" && !nx) xx = true;
        else if (option == "GET") get = true;
        else if (option == "KEEPTTL" && unit.empty()) keep_ttl = true;
        else if ((option == "EX" || option == "PX" || option == "EXAT" || option == "PXAT") &&
                 !keep_ttl && unit.empty() && more) {
            unit = option;
            expire = &arguments[++i];
        } else {
            return "-ERR syntax error\r\n";
        }
    }

    std::int64_t deadline_ms = 0;
    if (expire) {
        const std::string error = expire_deadline(*expire, unit, "set", deadline_ms);
        if (!error.empty()) return error;
    }

    std::string old_reply = "$-1\r\n";
    if (get) {
        bool wrong_type = false;
        const std::string* old = find_value<std::string>(database, arguments[1], wrong_type);
        if (wrong_type) return wrong_type_error;
        if (old) old_reply = protocol::encode_bulk_string(*old);
    }

    auto found = database.find_live(arguments[1]);
    const bool exists = found != database.values.end();
    if ((nx && exists) || (xx && !exists)) return get ? old_reply : "$-1\r\n";

    if (expire) {
        database.set(arguments[1], arguments[2], deadline_ms);
    } else if (keep_ttl && exists && found->second.expires_at_ms) {
        const std::int64_t kept = *found->second.expires_at_ms;
        database.set(arguments[1], arguments[2], kept);
    } else {
        database.set(arguments[1], arguments[2]);
    }
    return get ? old_reply : "+OK\r\n";
}

std::string mset_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count < 3 || count % 2 == 0) return wrong_argument_count(name);
    // Arguments after MSET alternate between a key and its value.
    for (std::size_t i = 1; i < count; i += 2) {
        database.set(arguments[i],arguments[i+1]);
    }
    return "+OK\r\n";
}

std::string get_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);
    auto found = database.find_live(arguments[1]);
    if (found == database.values.end()) return "$-1\r\n";

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if(stored_string == nullptr) return wrong_type_error;

    return protocol::encode_bulk_string(*stored_string);
}

std::string del_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count < 2) return wrong_argument_count(name);
    std::int64_t removed = 0;
    for (std::size_t i = 1; i < count; ++i) {
        removed += database.erase_live(arguments[i]);
    }
    return protocol::encode_integer(removed);
}

std::string exists_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count < 2) return wrong_argument_count(name);
    std::int64_t found_count = 0;
    for (std::size_t i = 1; i < count; i++) {
        if (database.find_live(arguments[i]) != database.values.end()) {
            found_count++;
        }
    }
    return protocol::encode_integer(found_count);
}

std::string dbsize_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 1) return wrong_argument_count(name);
    return protocol::encode_integer(
        static_cast<std::int64_t>(database.values.size()));
}

std::string mget_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count < 2) return wrong_argument_count(name);
    std::vector<std::string> elements;
    elements.reserve(count - 1);
    for (std::size_t i = 1; i < count; i++) {
        auto found = database.find_live(arguments[i]);
        if(found == database.values.end()){
            elements.push_back("$-1\r\n");
            continue;
        }

        auto* stored_string = std::get_if<std::string>(&found->second.value);
        elements.push_back(stored_string == nullptr ? "$-1\r\n" : protocol::encode_bulk_string(*stored_string)); 
    }
    return protocol::encode_array(elements);
}

std::string expire_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    std::int64_t seconds=0;
    if(!parse_int64(arguments[2],seconds)){
        return "-ERR value is not an integer or out of range\r\n"; 
    }

    const auto now_ms= std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    if(seconds>0 && seconds>(std::numeric_limits<std::int64_t>::max()-now_ms)/1000) {
        return "-ERR invalid expire time in 'expire' command\r\n";
    }
    const std::int64_t deadline_ms = seconds <= 0 ? now_ms : now_ms + seconds * 1000;

    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
}

std::string pttl_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// tells remaining expiry time in milliseconds
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count!=2) return wrong_argument_count(name);
    return protocol::encode_integer(database.pttl(arguments[1]));
}

std::string ttl_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// tells remaining expiry time in seconds
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count!=2) return wrong_argument_count(name);
    const std::int64_t remaining_ms = database.pttl(arguments[1]);
    if(remaining_ms < 0) {
        return protocol::encode_integer(remaining_ms);
    }
    return protocol::encode_integer((remaining_ms + 500) / 1000);
}

std::string persist_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// reomve the expiry time
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count!=2) return wrong_argument_count(name);
    return protocol::encode_integer(database.persist(arguments[1])?1:0);
}

std::string pexpire_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 3) return wrong_argument_count(name);

    std::int64_t milliseconds = 0;
    if (!parse_int64(arguments[2], milliseconds)) {
        return "-ERR value is not an integer or out of range\r\n";
    }

    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    if (milliseconds > 0 &&
        milliseconds > std::numeric_limits<std::int64_t>::max() - now_ms) {
        return "-ERR invalid expire time in 'pexpire' command\r\n";
    }

    const std::int64_t deadline_ms =
        milliseconds <= 0 ? now_ms : now_ms + milliseconds;

    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
}

std::string expireat_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {//set expires in unix seconds
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count!=3) return wrong_argument_count(name);
    std::int64_t unix_seconds = 0;
    if (!parse_int64(arguments[2], unix_seconds)) {
        return "-ERR value is not an integer or out of range\r\n";
    }

    if (unix_seconds > std::numeric_limits<std::int64_t>::max() / 1000 ||
        unix_seconds < std::numeric_limits<std::int64_t>::min() / 1000) {
        return "-ERR invalid expire time in 'expireat' command\r\n";
    }

    const std::int64_t deadline_ms = unix_seconds * 1000;
    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
}

std::string pexpireat_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// set expires in unix milliseconds
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 3) return wrong_argument_count(name);

    std::int64_t deadline_ms = 0;
    if (!parse_int64(arguments[2], deadline_ms)) {
        return "-ERR value is not an integer or out of range\r\n";
    }

    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
}

std::string pexpiretime_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// tells expirty time stamp in unix milliseconds
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2) return wrong_argument_count(name);
    return protocol::encode_integer(database.pexpiretime(arguments[1]));
}

std::string expiretime_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// this tells expiry time stamp in unix seconds
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);

    const std::int64_t deadline_ms = database.pexpiretime(arguments[1]);
    if (deadline_ms < 0) {
        return protocol::encode_integer(deadline_ms);
    }

    const std::int64_t deadline_seconds =
        deadline_ms / 1000 + (deadline_ms % 1000 >= 500 ? 1 : 0);

    return protocol::encode_integer(deadline_seconds);
}

std::string getdel_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// get and delete key
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count!=2) return wrong_argument_count(name);
    auto found = database.find_live(arguments[1]);
    if(found == database.values.end()){
        return "$-1\r\n";
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if (stored_string == nullptr) return wrong_type_error;

    std::string reply = protocol::encode_bulk_string(*stored_string);
    database.erase_entry(found);
    return reply;
}

std::string incr_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);
    if (found == database.values.end()) {
        database.set(arguments[1], "1");
        return protocol::encode_integer(1);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if(stored_string == nullptr) return wrong_type_error;

    std::int64_t value = 0;
    if (!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, value)) {
        return "-ERR value is not an integer or out of range\r\n";
    }
    if (value == std::numeric_limits<std::int64_t>::max()) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value++;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string decr_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);
    if (found == database.values.end()) {
        database.set(arguments[1], "-1");
        return protocol::encode_integer(-1);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if(stored_string == nullptr) return wrong_type_error;

    std::int64_t value = 0;
    if (!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, value)) {
        return "-ERR value is not an integer or out of range\r\n";
    }
    if (value == std::numeric_limits<std::int64_t>::min()) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value--;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string incrby_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);

    std::int64_t value = 0;
    if(!arithmetic_parse(arguments[2]) || !parse_int64(arguments[2], value)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    if(found == database.values.end()){
        database.set(arguments[1],arguments[2]);
        return protocol::encode_integer(value);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if (stored_string == nullptr) return wrong_type_error;

    std::int64_t stored_value=0;
    if(!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, stored_value)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    if ((value > 0 && stored_value > std::numeric_limits<std::int64_t>::max() - value) ||
        (value < 0 && stored_value < std::numeric_limits<std::int64_t>::min() - value)) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value = value + stored_value;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string decrby_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);

    std::int64_t value = 0;
    
    if(!arithmetic_parse(arguments[2]) || !parse_int64(arguments[2], value)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    if (value == std::numeric_limits<std::int64_t>::min()) {
        return "-ERR decrement would overflow\r\n";
    }
    value = -value;
    if(found == database.values.end()){
        database.set(arguments[1],std::to_string(value));
        return protocol::encode_integer(value);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if (stored_string == nullptr) return wrong_type_error;

    std::int64_t stored_value=0;
    if(!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, stored_value)){
        return "-ERR value is not an integer or out of range\r\n";
    }
    if ((value > 0 && stored_value > std::numeric_limits<std::int64_t>::max() - value) ||
        (value < 0 && stored_value < std::numeric_limits<std::int64_t>::min() - value)) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value = value + stored_value;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string lpush_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// push elements into the list data structure
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count < 3) return wrong_argument_count(name);
    std::size_t length=0;
    for(std::size_t i=2; i<count; i++){
        auto result = database.lpush(arguments[1],arguments[i]);
        if(result == std::nullopt) return wrong_type_error;

        length=*result;
    }
    return protocol::encode_integer(length);
}

std::string lrange_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 4) return wrong_argument_count(name);

    std::int64_t start = 0;
    std::int64_t stop = 0;
    if(!arithmetic_parse(arguments[2]) || !parse_int64(arguments[2], start) ||
       !arithmetic_parse(arguments[3]) || !parse_int64(arguments[3], stop)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    auto result = database.lrange(arguments[1], start, stop);
    if(result == std::nullopt) return wrong_type_error;

    std::vector<std::string> elements;
    elements.reserve(result->size());
    for(const auto& value : *result){
        elements.emplace_back(protocol::encode_bulk_string(value));
    }

    return protocol::encode_array(elements);
}

std::string rpush_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count < 3) return wrong_argument_count(name);

    std::size_t length = 0;
    for(std::size_t i = 2; i < count; i++){
        auto result = database.rpush(arguments[1], arguments[i]);
        if(result == std::nullopt) return wrong_type_error;
        length = *result;
    }

    return protocol::encode_integer(static_cast<std::int64_t>(length));
}

std::string pop_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2 && count != 3) return wrong_argument_count(name);

    const bool has_count = count == 3;
    std::int64_t pop_count = 1;

    if(has_count){
        if(!arithmetic_parse(arguments[2]) ||
        !parse_int64(arguments[2], pop_count)){
            return "-ERR value is not an integer or out of range\r\n";
        }
        if(pop_count < 0){
            return "-ERR value is out of range, must be positive\r\n";
        }
    }

    auto result = database.pop_list(
        arguments[1],
        static_cast<std::size_t>(pop_count),
        name == "LPOP");

    if(result.wrong_type) return wrong_type_error;

    // Redis uses a null array for the count form and a null bulk string otherwise.
    if(!result.found) return has_count ? "*-1\r\n" : "$-1\r\n";

    if(!has_count){
        return protocol::encode_bulk_string(result.elements[0]);
    }

    std::vector<std::string> encoded_elements;
    encoded_elements.reserve(result.elements.size());
    for(const auto& element : result.elements){
        encoded_elements.push_back(protocol::encode_bulk_string(element));
    }
    return protocol::encode_array(encoded_elements);
}

std::string llen_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2) return wrong_argument_count(name);

    auto result = database.llen(arguments[1]);
    if(result == std::nullopt) return wrong_type_error;

    return protocol::encode_integer(static_cast<std::int64_t>(*result));
}

std::string lindex_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);
    if(found == database.values.end()) return "$-1\r\n";

    auto* list = std::get_if<std::deque<std::string>>(&found->second.value);
    if(list == nullptr) return wrong_type_error;

    std::int64_t index = 0;
    if(!arithmetic_parse(arguments[2]) ||
    !parse_int64(arguments[2], index)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    const std::int64_t length = static_cast<std::int64_t>(list->size());

    // -1 means the last element, -2 the one before it.
    if(index < 0) index += length;
    if(index < 0 || index >= length) return "$-1\r\n";

    return protocol::encode_bulk_string((*list)[static_cast<std::size_t>(index)]);
}

std::string hset_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    // HSET key field value [field value ...]
    if(count < 4 || count % 2 != 0) return wrong_argument_count(name);

    std::int64_t added = 0;
    for(std::size_t i = 2; i < count; i += 2){
        auto result = database.hset(arguments[1], arguments[i], arguments[i + 1]);
        if(result == std::nullopt) return wrong_type_error;
        if(*result) added++;
    }

    // Replacing an existing field does not increase this count.
    return protocol::encode_integer(added);
}

std::string hget_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto result = database.hget(arguments[1], arguments[2]);
    if(result.wrong_type) return wrong_type_error;
    if(result.value == std::nullopt) return "$-1\r\n";

    return protocol::encode_bulk_string(*result.value);
}

std::string hdel_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    // HDEL key field [field ...]
    if(count < 3) return wrong_argument_count(name);

    std::int64_t removed = 0;
    for(std::size_t i = 2; i < count; i++){
        auto result = database.hdel(arguments[1], arguments[i]);
        if(result == std::nullopt) return wrong_type_error;
        if(*result) removed++;
    }

    return protocol::encode_integer(removed);
}

std::string hlen_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2) return wrong_argument_count(name);

    auto result = database.hlen(arguments[1]);
    if(result == std::nullopt) return wrong_type_error;

    return protocol::encode_integer(static_cast<std::int64_t>(*result));
}

std::string sadd_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    // SADD key member [member ...]
    if(count < 3) return wrong_argument_count(name);

    std::int64_t added = 0;
    for(std::size_t i = 2; i < count; i++){
        auto result = database.sadd(arguments[1], arguments[i]);
        if(result == std::nullopt) return wrong_type_error;
        if(*result) added++;
    }

    return protocol::encode_integer(added);
}

std::string srem_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    // SREM key member [member ...]
    if(count < 3) return wrong_argument_count(name);

    std::int64_t removed = 0;
    for(std::size_t i = 2; i < count; i++){
        auto result = database.srem(arguments[1], arguments[i]);
        if(result == std::nullopt) return wrong_type_error;
        if(*result) removed++;
    }

    return protocol::encode_integer(removed);
}

std::string sismember_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto result = database.sismember(arguments[1], arguments[2]);
    if(result == std::nullopt) return wrong_type_error;

    return protocol::encode_integer(*result ? 1 : 0);
}

std::string scard_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2) return wrong_argument_count(name);

    auto result = database.scard(arguments[1]);
    if(result == std::nullopt) return wrong_type_error;

    return protocol::encode_integer(static_cast<std::int64_t>(*result));
}

std::string smembers_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2) return wrong_argument_count(name);

    auto result = database.smembers(arguments[1]);
    if(result == std::nullopt) return wrong_type_error;

    std::vector<std::string> encoded_members;
    encoded_members.reserve(result->size());
    for(const auto& member : *result){
        encoded_members.push_back(protocol::encode_bulk_string(member));
    }

    return protocol::encode_array(encoded_members);
}

// ---------------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------------

std::string append_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (value == nullptr) {
        database.set(arguments[1], arguments[2]);
        return protocol::encode_integer(static_cast<std::int64_t>(arguments[2].size()));
    }
    if (value->size() + arguments[2].size() > protocol::max_bulk_length) return too_big_error;
    *value += arguments[2];
    return protocol::encode_integer(static_cast<std::int64_t>(value->size()));
}

std::string strlen_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    return protocol::encode_integer(value ? static_cast<std::int64_t>(value->size()) : 0);
}

// GETRANGE key start end (also SUBSTR): the bytes start..end, both included; negative
// indexes count from the end. Same index rules as Redis's getrangeCommand().
std::string getrange_command(const std::string& name, const std::vector<std::string>& arguments,
                             storage::Database& database) {
    (void)name;
    std::int64_t start = 0;
    std::int64_t end = 0;
    if (!parse_integer(arguments[2], start) || !parse_integer(arguments[3], end)) return not_integer_error;
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (value == nullptr) return "$0\r\n\r\n";

    const std::int64_t length = static_cast<std::int64_t>(value->size());
    if (start < 0 && end < 0 && start > end) return "$0\r\n\r\n";
    if (start < 0) start += length;
    if (end < 0) end += length;
    if (start < 0) start = 0;
    if (end < 0) end = 0;
    if (end >= length) end = length - 1;
    if (start > end || length == 0) return "$0\r\n\r\n";
    return protocol::encode_bulk_string(value->substr(static_cast<std::size_t>(start),
                                                      static_cast<std::size_t>(end - start + 1)));
}

// SETRANGE key offset value: overwrite from offset on, padding with \0 bytes if needed.
std::string setrange_command(const std::string& name, const std::vector<std::string>& arguments,
                             storage::Database& database) {
    (void)name;
    std::int64_t offset = 0;
    if (!parse_integer(arguments[2], offset)) return not_integer_error;
    if (offset < 0) return "-ERR offset is out of range\r\n";
    const std::string& part = arguments[3];

    bool wrong_type = false;
    std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (value == nullptr && part.empty()) return ":0\r\n";// nothing to set, no key created
    if (value != nullptr && part.empty()) return protocol::encode_integer(static_cast<std::int64_t>(value->size()));
    if (static_cast<std::uint64_t>(offset) + part.size() > protocol::max_bulk_length) return too_big_error;
    if (value == nullptr) value = &create_value<std::string>(database, arguments[1]);

    const std::size_t at = static_cast<std::size_t>(offset);
    if (value->size() < at + part.size()) value->resize(at + part.size(), '\0');
    value->replace(at, part.size(), part);
    return protocol::encode_integer(static_cast<std::int64_t>(value->size()));
}

// GETSET key value: SET that replies with the old value (and drops the expiry).
std::string getset_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    const std::string reply = value ? protocol::encode_bulk_string(*value) : "$-1\r\n";
    database.set(arguments[1], arguments[2]);
    return reply;
}

// GETEX key [EX s | PX ms | EXAT ts | PXAT ms-ts | PERSIST]: GET that also changes the
// expiry. Option rules as in Redis's parseExtendedStringArgumentsOrReply().
std::string getex_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::string unit;
    const std::string* expire = nullptr;
    bool persist = false;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        const std::string option = uppercase_ascii(arguments[i]);
        const bool more = i + 1 < arguments.size();
        if (option == "PERSIST" && unit.empty()) {
            persist = true;
        } else if ((option == "EX" || option == "PX" || option == "EXAT" || option == "PXAT") &&
                   !persist && unit.empty() && more) {
            unit = option;
            expire = &arguments[++i];
        } else {
            return syntax_error;
        }
    }
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (value == nullptr) return "$-1\r\n";

    std::int64_t deadline = 0;
    if (expire) {
        const std::string error = expire_deadline(*expire, unit, "getex", deadline);
        if (!error.empty()) return error;
    }
    const std::string reply = protocol::encode_bulk_string(*value);
    if (expire) {
        database.expires_at(arguments[1], deadline);// a past EXAT/PXAT deletes the key
    } else if (persist) {
        database.persist(arguments[1]);
    }
    return reply;
}

std::string setnx_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    if (database.find_live(arguments[1]) != database.values.end()) return ":0\r\n";
    database.set(arguments[1], arguments[2]);
    return ":1\r\n";
}

// SETEX key seconds value / PSETEX key milliseconds value.
std::string setex_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    std::int64_t deadline = 0;
    const std::string error = expire_deadline(arguments[2], name == "SETEX" ? "EX" : "PX",
                                              lower_ascii(name), deadline);
    if (!error.empty()) return error;
    database.set(arguments[1], arguments[3], deadline);
    return "+OK\r\n";
}

// MSETNX key value [key value ...]: all or nothing; 0 if any key exists.
std::string msetnx_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    if (arguments.size() % 2 == 0) return wrong_argument_count(name);
    for (std::size_t i = 1; i < arguments.size(); i += 2) {
        if (database.find_live(arguments[i]) != database.values.end()) return ":0\r\n";
    }
    for (std::size_t i = 1; i < arguments.size(); i += 2) database.set(arguments[i], arguments[i + 1]);
    return ":1\r\n";
}

// INCRBYFLOAT key increment: long double arithmetic and formatting, as in Redis.
std::string incrbyfloat_command(const std::string& name, const std::vector<std::string>& arguments,
                                storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    long double current = 0;
    long double increment = 0;
    if ((value != nullptr && !parse_long_double(*value, current)) ||
        !parse_long_double(arguments[2], increment)) return not_float_error;
    const long double result = current + increment;
    if (std::isnan(result) || std::isinf(result)) return "-ERR increment would produce NaN or Infinity\r\n";
    const std::string text = format_long_double(result);
    if (value != nullptr) *value = text;// keeps the expiry, like Redis
    else database.set(arguments[1], text);
    return protocol::encode_bulk_string(text);
}

/*
LCS key1 key2 [LEN] [IDX] [MINMATCHLEN len] [WITHMATCHLEN]: the longest common
subsequence of two strings, by the classic dynamic-programming table, walked back from
the end exactly like Redis's lcsCommand() so the same ranges come out in the same order.
*/
std::string lcs_command(const std::string& name, const std::vector<std::string>& arguments,
                        storage::Database& database) {
    (void)name;
    bool wrong_a = false;
    bool wrong_b = false;
    const std::string* a_value = find_value<std::string>(database, arguments[1], wrong_a);
    const std::string* b_value = find_value<std::string>(database, arguments[2], wrong_b);
    if (wrong_a || wrong_b) return "-ERR The specified keys must contain string values\r\n";
    const std::string empty;
    const std::string& a = a_value ? *a_value : empty;
    const std::string& b = b_value ? *b_value : empty;

    bool get_length = false;
    bool get_index = false;
    bool with_match_length = false;
    std::int64_t min_match_length = 0;
    for (std::size_t i = 3; i < arguments.size(); i++) {
        const std::string option = uppercase_ascii(arguments[i]);
        if (option == "IDX") get_index = true;
        else if (option == "LEN") get_length = true;
        else if (option == "WITHMATCHLEN") with_match_length = true;
        else if (option == "MINMATCHLEN" && i + 1 < arguments.size()) {
            if (!parse_integer(arguments[++i], min_match_length)) return not_integer_error;
            if (min_match_length < 0) min_match_length = 0;
        } else {
            return syntax_error;
        }
    }
    if (get_length && get_index) return "-ERR If you want both the length and indexes, please just use IDX.\r\n";

    const std::size_t a_length = a.size();
    const std::size_t b_length = b.size();
    const std::uint64_t cells = static_cast<std::uint64_t>(a_length + 1) * (b_length + 1);
    if (cells * sizeof(std::uint32_t) > protocol::max_bulk_length) {
        return "-ERR Insufficient memory, transient memory for LCS exceeds proto-max-bulk-len\r\n";
    }
    std::vector<std::uint32_t> table(static_cast<std::size_t>(cells), 0);
    auto at = [&](std::size_t i, std::size_t j) -> std::uint32_t& { return table[j + i * (b_length + 1)]; };
    for (std::size_t i = 1; i <= a_length; i++) {
        for (std::size_t j = 1; j <= b_length; j++) {
            if (a[i - 1] == b[j - 1]) at(i, j) = at(i - 1, j - 1) + 1;
            else at(i, j) = std::max(at(i - 1, j), at(i, j - 1));
        }
    }
    const std::uint32_t total = at(a_length, b_length);
    if (get_length) return protocol::encode_integer(total);

    std::string result(total, '\0');
    std::vector<std::string> ranges;
    std::size_t position = total;
    std::size_t i = a_length;
    std::size_t j = b_length;
    std::size_t a_start = a_length;// a_length: no range open
    std::size_t a_end = 0;
    std::size_t b_start = 0;
    std::size_t b_end = 0;
    while (i > 0 && j > 0) {
        bool emit = false;
        if (a[i - 1] == b[j - 1]) {
            result[position - 1] = a[i - 1];
            if (a_start == a_length) {
                a_start = a_end = i - 1;
                b_start = b_end = j - 1;
            } else if (a_start == i && b_start == j) {// still contiguous: extend backwards
                a_start--;
                b_start--;
            } else {
                emit = true;
            }
            if (a_start == 0 || b_start == 0) emit = true;
            position--;
            i--;
            j--;
        } else {
            if (at(i - 1, j) > at(i, j - 1)) i--;
            else j--;
            if (a_start != a_length) emit = true;
        }
        const std::size_t match_length = a_end - a_start + 1;
        if (emit) {
            if (get_index && (min_match_length == 0 || match_length >= static_cast<std::size_t>(min_match_length))) {
                std::vector<std::string> range{
                    protocol::encode_array({protocol::encode_integer(static_cast<std::int64_t>(a_start)),
                                            protocol::encode_integer(static_cast<std::int64_t>(a_end))}),
                    protocol::encode_array({protocol::encode_integer(static_cast<std::int64_t>(b_start)),
                                            protocol::encode_integer(static_cast<std::int64_t>(b_end))})};
                if (with_match_length) range.push_back(protocol::encode_integer(static_cast<std::int64_t>(match_length)));
                ranges.push_back(protocol::encode_array(range));
            }
            a_start = a_length;
        }
    }
    if (!get_index) return protocol::encode_bulk_string(result);
    return protocol::encode_array({protocol::encode_bulk_string("matches"), protocol::encode_array(ranges),
                                   protocol::encode_bulk_string("len"), protocol::encode_integer(total)});
}

// ---------------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------------

// LPUSHX / RPUSHX key element...: push only if the list exists. Replies the length.
std::string pushx_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return ":0\r\n";
    for (std::size_t i = 2; i < arguments.size(); i++) {
        if (name == "LPUSHX") list->push_front(arguments[i]);
        else list->push_back(arguments[i]);
    }
    return protocol::encode_integer(static_cast<std::int64_t>(list->size()));
}

std::string lset_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return "-ERR no such key\r\n";
    std::int64_t index = 0;// parsed after the lookup, as in Redis
    if (!parse_integer(arguments[2], index)) return not_integer_error;
    const std::int64_t length = static_cast<std::int64_t>(list->size());
    if (index < 0) index += length;
    if (index < 0 || index >= length) return "-ERR index out of range\r\n";
    (*list)[static_cast<std::size_t>(index)] = arguments[3];
    return "+OK\r\n";
}

// LTRIM key start stop: keep only that range (Redis's index rules).
std::string ltrim_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::int64_t start = 0;
    std::int64_t end = 0;
    if (!parse_integer(arguments[2], start) || !parse_integer(arguments[3], end)) return not_integer_error;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return "+OK\r\n";
    const std::int64_t length = static_cast<std::int64_t>(list->size());
    if (start < 0) start += length;
    if (end < 0) end += length;
    if (start < 0) start = 0;
    std::int64_t remove_left = 0;
    std::int64_t remove_right = 0;
    if (start > end || start >= length) {
        remove_left = length;// everything goes
    } else {
        if (end >= length) end = length - 1;
        remove_left = start;
        remove_right = length - end - 1;
    }
    list->erase(list->begin(), list->begin() + remove_left);
    list->erase(list->end() - std::min<std::int64_t>(remove_right, static_cast<std::int64_t>(list->size())), list->end());
    delete_if_empty(database, arguments[1]);
    return "+OK\r\n";
}

// LREM key count element: count > 0 removes from the head, < 0 from the tail, 0 all.
std::string lrem_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    std::int64_t count = 0;
    const std::string error = parse_ranged(arguments[2], -std::numeric_limits<std::int64_t>::max(),
                                           std::numeric_limits<std::int64_t>::max(), nullptr, count);
    if (!error.empty()) return error;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return ":0\r\n";
    const std::string& element = arguments[3];
    const std::uint64_t limit = count == 0 ? std::numeric_limits<std::uint64_t>::max()
                                           : static_cast<std::uint64_t>(count < 0 ? -count : count);
    std::uint64_t removed = 0;
    if (count >= 0) {
        for (auto it = list->begin(); it != list->end() && removed < limit;) {
            if (*it == element) { it = list->erase(it); removed++; }
            else ++it;
        }
    } else {
        for (std::size_t i = list->size(); i > 0 && removed < limit; i--) {
            if ((*list)[i - 1] == element) { list->erase(list->begin() + static_cast<std::ptrdiff_t>(i - 1)); removed++; }
        }
    }
    delete_if_empty(database, arguments[1]);
    return protocol::encode_integer(static_cast<std::int64_t>(removed));
}

// LINSERT key BEFORE|AFTER pivot element: new length, -1 if no pivot, 0 if no key.
std::string linsert_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    const std::string where = uppercase_ascii(arguments[2]);
    if (where != "BEFORE" && where != "AFTER") return syntax_error;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return ":0\r\n";
    auto pivot = std::find(list->begin(), list->end(), arguments[3]);
    if (pivot == list->end()) return ":-1\r\n";
    if (where == "AFTER") ++pivot;
    list->insert(pivot, arguments[4]);
    return protocol::encode_integer(static_cast<std::int64_t>(list->size()));
}

// "LEFT" / "RIGHT" -> true for LEFT; false with an error for anything else.
bool parse_side(const std::string& text, bool& left) {
    const std::string side = uppercase_ascii(text);
    left = side == "LEFT";
    return left || side == "RIGHT";
}

// Pops one element from `from_left` side of source and pushes it on `to_left` side of
// destination (which may be the same list: a rotation). Replies the element.
std::string move_element(storage::Database& database, const std::string& source_key,
                         const std::string& destination_key, bool from_left, bool to_left) {
    bool wrong_type = false;
    List* source = find_value<List>(database, source_key, wrong_type);
    if (wrong_type) return wrong_type_error;
    if (source == nullptr) return "$-1\r\n";
    List* destination = find_value<List>(database, destination_key, wrong_type);
    if (wrong_type) return wrong_type_error;

    std::string element = from_left ? source->front() : source->back();
    if (from_left) source->pop_front();
    else source->pop_back();
    if (destination == nullptr) {
        if (source_key == destination_key) destination = source;// it was the last element
        else destination = &create_value<List>(database, destination_key);
    }
    if (to_left) destination->push_front(element);
    else destination->push_back(element);
    delete_if_empty(database, source_key);
    return protocol::encode_bulk_string(element);
}

std::string lmove_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    bool from_left = false;
    bool to_left = false;
    if (!parse_side(arguments[3], from_left) || !parse_side(arguments[4], to_left)) return syntax_error;
    return move_element(database, arguments[1], arguments[2], from_left, to_left);
}

std::string rpoplpush_command(const std::string& name, const std::vector<std::string>& arguments,
                              storage::Database& database) {
    (void)name;
    return move_element(database, arguments[1], arguments[2], false, true);
}

// LMPOP numkeys key [key ...] LEFT|RIGHT [COUNT count]: pops from the first non-empty
// list. Replies [key, [elements]], or a null array if all are empty.
std::string lmpop_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::int64_t key_count = 0;
    std::string error = parse_ranged(arguments[1], 1, std::numeric_limits<std::int64_t>::max(),
                                     "numkeys should be greater than 0", key_count);
    if (!error.empty()) return error;
    const std::size_t where_index = 1 + static_cast<std::size_t>(key_count) + 1;
    if (static_cast<std::uint64_t>(key_count) >= arguments.size() || where_index >= arguments.size()) return syntax_error;
    bool left = false;
    if (!parse_side(arguments[where_index], left)) return syntax_error;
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

    for (std::size_t k = 2; k < where_index; k++) {
        bool wrong_type = false;
        List* list = find_value<List>(database, arguments[k], wrong_type);
        if (wrong_type) return wrong_type_error;
        if (list == nullptr) continue;
        std::vector<std::string> popped;
        while (!list->empty() && static_cast<std::int64_t>(popped.size()) < count) {
            popped.push_back(left ? list->front() : list->back());
            if (left) list->pop_front();
            else list->pop_back();
        }
        delete_if_empty(database, arguments[k]);
        return protocol::encode_array({protocol::encode_bulk_string(arguments[k]), bulk_array(popped)});
    }
    return "*-1\r\n";
}

// LPOS key element [RANK rank] [COUNT num] [MAXLEN len]: positions of matches.
std::string lpos_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    std::int64_t rank = 1;
    std::int64_t count = -1;// -1: COUNT not given
    std::int64_t max_length = 0;
    for (std::size_t i = 3; i < arguments.size(); i++) {
        const std::string option = uppercase_ascii(arguments[i]);
        const bool more = i + 1 < arguments.size();
        std::string error;
        if (option == "RANK" && more) {
            error = parse_ranged(arguments[++i], -std::numeric_limits<std::int64_t>::max(),
                                 std::numeric_limits<std::int64_t>::max(), nullptr, rank);
            if (error.empty() && rank == 0) {
                error = "-ERR RANK can't be zero: use 1 to start from the first match, 2 from the second ... "
                        "or use negative to start from the end of the list\r\n";
            }
        } else if (option == "COUNT" && more) {
            error = parse_ranged(arguments[++i], 0, std::numeric_limits<std::int64_t>::max(),
                                 "COUNT can't be negative", count);
        } else if (option == "MAXLEN" && more) {
            error = parse_ranged(arguments[++i], 0, std::numeric_limits<std::int64_t>::max(),
                                 "MAXLEN can't be negative", max_length);
        } else {
            error = syntax_error;
        }
        if (!error.empty()) return error;
    }
    const bool from_tail = rank < 0;
    if (from_tail) rank = -rank;

    bool wrong_type = false;
    const List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return count != -1 ? "*0\r\n" : "$-1\r\n";

    const std::int64_t length = static_cast<std::int64_t>(list->size());
    std::vector<std::string> positions;
    std::int64_t matches = 0;
    for (std::int64_t step = 0; step < length && (max_length == 0 || step < max_length); step++) {
        const std::int64_t index = from_tail ? length - 1 - step : step;
        if ((*list)[static_cast<std::size_t>(index)] != arguments[2]) continue;
        if (++matches < rank) continue;
        if (count == -1) return protocol::encode_integer(index);
        positions.push_back(protocol::encode_integer(index));
        if (count != 0 && matches - rank + 1 >= count) break;
    }
    if (count == -1) return "$-1\r\n";
    return protocol::encode_array(positions);
}

// ---------------------------------------------------------------------------------
// Hashes
// ---------------------------------------------------------------------------------

std::string hsetnx_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (hash == nullptr) hash = &create_value<storage::Hash>(database, arguments[1]);
    return hash->emplace(arguments[2], arguments[3]).second ? ":1\r\n" : ":0\r\n";
}

// HMSET: the old name of HSET, replying +OK.
std::string hmset_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    if (arguments.size() % 2 != 0) return wrong_argument_count(name);
    bool wrong_type = false;
    storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (hash == nullptr) hash = &create_value<storage::Hash>(database, arguments[1]);
    for (std::size_t i = 2; i < arguments.size(); i += 2) hash->insert_or_assign(arguments[i], arguments[i + 1]);
    return "+OK\r\n";
}

std::string hmget_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::vector<std::string> values;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        auto field = hash ? hash->find(arguments[i]) : storage::Hash::const_iterator{};
        values.push_back(hash && field != hash->end() ? protocol::encode_bulk_string(field->second) : "$-1\r\n");
    }
    return protocol::encode_array(values);
}

// HGETALL, HKEYS, HVALS: in the hash's own (unspecified) order, as in Redis.
std::string hgetall_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    bool wrong_type = false;
    const storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::vector<std::string> items;
    if (hash != nullptr) {
        for (const auto& [field, value] : *hash) {
            if (name != "HVALS") items.push_back(field);
            if (name != "HKEYS") items.push_back(value);
        }
    }
    return bulk_array(items);
}

std::string hexists_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    return hash && hash->count(arguments[2]) ? ":1\r\n" : ":0\r\n";
}

std::string hstrlen_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (hash == nullptr) return ":0\r\n";
    auto field = hash->find(arguments[2]);
    return protocol::encode_integer(field == hash->end() ? 0 : static_cast<std::int64_t>(field->second.size()));
}

std::string hincrby_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    std::int64_t increment = 0;
    if (!parse_integer(arguments[3], increment)) return not_integer_error;
    bool wrong_type = false;
    storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::int64_t current = 0;
    if (hash != nullptr) {
        auto field = hash->find(arguments[2]);
        if (field != hash->end() && !parse_integer(field->second, current)) return "-ERR hash value is not an integer\r\n";
    }
    if ((increment < 0 && current < 0 && increment < std::numeric_limits<std::int64_t>::min() - current) ||
        (increment > 0 && current > 0 && increment > std::numeric_limits<std::int64_t>::max() - current)) {
        return "-ERR increment or decrement would overflow\r\n";
    }
    if (hash == nullptr) hash = &create_value<storage::Hash>(database, arguments[1]);
    const std::int64_t result = current + increment;
    hash->insert_or_assign(arguments[2], std::to_string(result));
    return protocol::encode_integer(result);
}

std::string hincrbyfloat_command(const std::string& name, const std::vector<std::string>& arguments,
                                 storage::Database& database) {
    (void)name;
    long double increment = 0;
    if (!parse_long_double(arguments[3], increment)) return not_float_error;
    if (std::isnan(increment) || std::isinf(increment)) return "-ERR value is NaN or Infinity\r\n";
    bool wrong_type = false;
    storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    long double current = 0;
    if (hash != nullptr) {
        auto field = hash->find(arguments[2]);
        if (field != hash->end() && !parse_long_double(field->second, current)) return "-ERR hash value is not a float\r\n";
    }
    const long double result = current + increment;
    if (std::isnan(result) || std::isinf(result)) return "-ERR increment would produce NaN or Infinity\r\n";
    if (hash == nullptr) hash = &create_value<storage::Hash>(database, arguments[1]);
    const std::string text = format_long_double(result);
    hash->insert_or_assign(arguments[2], text);
    return protocol::encode_bulk_string(text);
}

// HGETDEL key FIELDS numfields field...: the values, and the fields are deleted.
std::string hgetdel_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (uppercase_ascii(arguments[2]) != "FIELDS") {
        return "-ERR Mandatory argument FIELDS is missing or not at the right position\r\n";
    }
    std::int64_t field_count = 0;
    const std::string error = parse_ranged(arguments[3], 1, std::numeric_limits<std::int64_t>::max(),
                                           "Number of fields must be a positive integer", field_count);
    if (!error.empty()) return error;
    if (static_cast<std::uint64_t>(field_count) != arguments.size() - 4) {
        return "-ERR The `numfields` parameter must match the number of arguments\r\n";
    }
    std::vector<std::string> values;
    for (std::size_t i = 4; i < arguments.size(); i++) {
        auto field = hash ? hash->find(arguments[i]) : storage::Hash::iterator{};
        if (hash && field != hash->end()) {
            values.push_back(protocol::encode_bulk_string(field->second));
            hash->erase(field);
        } else {
            values.push_back("$-1\r\n");
        }
    }
    delete_if_empty(database, arguments[1]);
    return protocol::encode_array(values);
}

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

std::string hrandfield_command(const std::string& name, const std::vector<std::string>& arguments,
                               storage::Database& database) {
    (void)name;
    const std::size_t argument_count = arguments.size();
    std::int64_t count = 0;
    bool with_values = false;
    if (argument_count >= 3) {
        const std::string error = parse_ranged(arguments[2], -std::numeric_limits<std::int64_t>::max(),
                                               std::numeric_limits<std::int64_t>::max(), nullptr, count);
        if (!error.empty()) return error;
        if (argument_count > 4 || (argument_count == 4 && uppercase_ascii(arguments[3]) != "WITHVALUES")) return syntax_error;
        if (argument_count == 4) {
            with_values = true;
            if (count < -std::numeric_limits<std::int64_t>::max() / 2 || count > std::numeric_limits<std::int64_t>::max() / 2) {
                return "-ERR value is out of range\r\n";
            }
        }
    }
    bool wrong_type = false;
    const storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (argument_count == 2) {
        if (hash == nullptr) return "$-1\r\n";
        return protocol::encode_bulk_string(random_element(*hash, random_engine()).first);
    }
    if (hash == nullptr || count == 0) return "*0\r\n";
    std::vector<std::string> out;
    random_elements(*hash, count, out, [&](const auto& field, std::vector<std::string>& items) {
        items.push_back(field.first);
        if (with_values) items.push_back(field.second);
    });
    return bulk_array(out);
}

std::string hscan_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    if (!valid_cursor(arguments[2])) return "-ERR invalid cursor\r\n";
    bool wrong_type = false;
    const storage::Hash* hash = find_value<storage::Hash>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (hash == nullptr) return scan_reply({});
    const std::string* pattern = nullptr;
    bool novalues = false;
    const std::string error = parse_element_scan(arguments, true, pattern, novalues);
    if (!error.empty()) return error;
    std::vector<std::string> items;
    if (hash != nullptr) {
        for (const auto& [field, value] : *hash) {
            if (pattern && !glob_match(*pattern, field)) continue;
            items.push_back(field);
            if (!novalues) items.push_back(value);
        }
    }
    return scan_reply(items);
}

// ---------------------------------------------------------------------------------
// Sets
// ---------------------------------------------------------------------------------

std::string smismember_command(const std::string& name, const std::vector<std::string>& arguments,
                               storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const storage::Set* set = find_value<storage::Set>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::vector<std::string> answers;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        answers.push_back(set && set->count(arguments[i]) ? ":1\r\n" : ":0\r\n");
    }
    return protocol::encode_array(answers);
}

std::string smove_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    bool wrong_source = false;
    bool wrong_destination = false;
    storage::Set* source = find_value<storage::Set>(database, arguments[1], wrong_source);
    storage::Set* destination = find_value<storage::Set>(database, arguments[2], wrong_destination);
    if (source == nullptr && !wrong_source) return ":0\r\n";
    if (wrong_source || wrong_destination) return wrong_type_error;
    if (arguments[1] == arguments[2]) return source->count(arguments[3]) ? ":1\r\n" : ":0\r\n";
    if (source->erase(arguments[3]) == 0) return ":0\r\n";
    delete_if_empty(database, arguments[1]);
    if (destination == nullptr) destination = &create_value<storage::Set>(database, arguments[2]);
    destination->insert(arguments[3]);
    return ":1\r\n";
}

/*
SPOP key [count]: removes random members. Random, so replaying "SPOP" from the AOF
would remove OTHER members: the command is logged instead as "SREM key <the members it
removed>" (Database::log_instead), as Redis does.
*/
std::string spop_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    if (arguments.size() > 3) return syntax_error;
    const bool has_count = arguments.size() == 3;
    std::int64_t count = 1;
    if (has_count) {
        const std::string error = parse_ranged(arguments[2], 0, std::numeric_limits<std::int64_t>::max(),
                                               "value is out of range, must be positive", count);
        if (!error.empty()) return error;
    }
    bool wrong_type = false;
    storage::Set* set = find_value<storage::Set>(database, arguments[1], wrong_type);
    if (set == nullptr && !wrong_type) return has_count ? "*0\r\n" : "$-1\r\n";
    if (wrong_type) return wrong_type_error;
    if (count == 0) return "*0\r\n";

    std::vector<std::string> popped;
    random_elements(*set, count, popped, [](const std::string& member, std::vector<std::string>& out) {
        out.push_back(member);
    });
    for (const auto& member : popped) set->erase(member);
    delete_if_empty(database, arguments[1]);

    std::vector<std::string> srem{"SREM", arguments[1]};
    srem.insert(srem.end(), popped.begin(), popped.end());
    database.log_instead.push_back(std::move(srem));
    if (!has_count) return protocol::encode_bulk_string(popped[0]);
    return bulk_array(popped);
}

std::string srandmember_command(const std::string& name, const std::vector<std::string>& arguments,
                                storage::Database& database) {
    (void)name;
    if (arguments.size() > 3) return syntax_error;
    std::int64_t count = 0;
    if (arguments.size() == 3) {
        const std::string error = parse_ranged(arguments[2], -std::numeric_limits<std::int64_t>::max(),
                                               std::numeric_limits<std::int64_t>::max(), nullptr, count);
        if (!error.empty()) return error;
    }
    bool wrong_type = false;
    const storage::Set* set = find_value<storage::Set>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (arguments.size() == 2) {
        if (set == nullptr) return "$-1\r\n";
        return protocol::encode_bulk_string(random_element(*set, random_engine()));
    }
    if (set == nullptr || count == 0) return "*0\r\n";
    std::vector<std::string> out;
    random_elements(*set, count, out, [](const std::string& member, std::vector<std::string>& items) {
        items.push_back(member);
    });
    return bulk_array(out);
}

/*
The sets named by keys[first..], for SINTER / SUNION / SDIFF and their STORE forms. A
missing key counts as an empty set. Returns false (with the WRONGTYPE reply) if one of
them is not a set: as in Redis, every key is checked before anything is computed.
*/
bool load_sets(storage::Database& database, const std::vector<std::string>& arguments,
               std::size_t first, std::size_t end, std::vector<const storage::Set*>& sets) {
    for (std::size_t i = first; i < end; i++) {
        bool wrong_type = false;
        const storage::Set* set = find_value<storage::Set>(database, arguments[i], wrong_type);
        if (wrong_type) return false;
        sets.push_back(set);
    }
    return true;
}

enum class SetOperation { intersection, set_union, difference };

storage::Set combine_sets(const std::vector<const storage::Set*>& sets, SetOperation operation,
                          std::uint64_t limit = 0) {
    storage::Set result;
    if (operation == SetOperation::set_union) {
        for (const auto* set : sets) if (set) result.insert(set->begin(), set->end());
    } else if (operation == SetOperation::difference) {
        if (sets[0] == nullptr) return result;
        for (const auto& member : *sets[0]) {
            bool elsewhere = false;
            for (std::size_t i = 1; i < sets.size() && !elsewhere; i++) elsewhere = sets[i] && sets[i]->count(member);
            if (!elsewhere) result.insert(member);
        }
    } else {
        for (const auto* set : sets) if (set == nullptr) return result;// empty with an empty set
        // walk the smallest set, check the others
        const storage::Set* smallest = *std::min_element(sets.begin(), sets.end(),
            [](const storage::Set* a, const storage::Set* b) { return a->size() < b->size(); });
        for (const auto& member : *smallest) {
            bool everywhere = true;
            for (const auto* set : sets) if (set != smallest && !set->count(member)) { everywhere = false; break; }
            if (everywhere) {
                result.insert(member);
                if (limit != 0 && result.size() >= limit) break;
            }
        }
    }
    return result;
}

SetOperation operation_of(const std::string& name) {
    if (name.rfind("SINTER", 0) == 0) return SetOperation::intersection;
    if (name.rfind("SUNION", 0) == 0) return SetOperation::set_union;
    return SetOperation::difference;
}

// SINTER / SUNION / SDIFF key [key ...]
std::string set_operation_command(const std::string& name, const std::vector<std::string>& arguments,
                                  storage::Database& database) {
    std::vector<const storage::Set*> sets;
    if (!load_sets(database, arguments, 1, arguments.size(), sets)) return wrong_type_error;
    const storage::Set result = combine_sets(sets, operation_of(name));
    return bulk_array(result);
}

// SINTERSTORE / SUNIONSTORE / SDIFFSTORE destination key [key ...]: the result replaces
// destination (deleted if the result is empty). Replies its size.
std::string set_store_command(const std::string& name, const std::vector<std::string>& arguments,
                              storage::Database& database) {
    std::vector<const storage::Set*> sets;
    if (!load_sets(database, arguments, 2, arguments.size(), sets)) return wrong_type_error;
    storage::Set result = combine_sets(sets, operation_of(name));
    const std::int64_t size = static_cast<std::int64_t>(result.size());
    database.find_live(arguments[1]);// an expired destination is deleted (and logged) first
    if (result.empty()) {
        database.erase_live(arguments[1]);
    } else {
        store_value(database, arguments[1], std::move(result));
    }
    return protocol::encode_integer(size);
}

// SINTERCARD numkeys key [key ...] [LIMIT limit]: the size of the intersection.
std::string sintercard_command(const std::string& name, const std::vector<std::string>& arguments,
                               storage::Database& database) {
    (void)name;
    std::int64_t key_count = 0;
    std::string error = parse_ranged(arguments[1], 1, std::numeric_limits<std::int64_t>::max(),
                                     "numkeys should be greater than 0", key_count);
    if (!error.empty()) return error;
    if (static_cast<std::uint64_t>(key_count) > arguments.size() - 2) {
        return "-ERR Number of keys can't be greater than number of args\r\n";
    }
    const std::size_t end = 2 + static_cast<std::size_t>(key_count);
    std::int64_t limit = 0;
    for (std::size_t i = end; i < arguments.size(); i++) {
        if (uppercase_ascii(arguments[i]) == "LIMIT" && i + 1 < arguments.size()) {
            error = parse_ranged(arguments[++i], 0, std::numeric_limits<std::int64_t>::max(),
                                 "LIMIT can't be negative", limit);
            if (!error.empty()) return error;
        } else {
            return syntax_error;
        }
    }
    std::vector<const storage::Set*> sets;
    if (!load_sets(database, arguments, 2, end, sets)) return wrong_type_error;
    return protocol::encode_integer(static_cast<std::int64_t>(
        combine_sets(sets, SetOperation::intersection, static_cast<std::uint64_t>(limit)).size()));
}

std::string sscan_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    if (!valid_cursor(arguments[2])) return "-ERR invalid cursor\r\n";
    bool wrong_type = false;
    const storage::Set* set = find_value<storage::Set>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (set == nullptr) return scan_reply({});
    const std::string* pattern = nullptr;
    bool novalues = false;
    const std::string error = parse_element_scan(arguments, false, pattern, novalues);
    if (!error.empty()) return error;
    std::vector<std::string> members;
    if (set != nullptr) {
        for (const auto& member : *set) {
            if (!pattern || glob_match(*pattern, member)) members.push_back(member);
        }
    }
    return scan_reply(members);
}

// ---------------------------------------------------------------------------------
// Sorted sets (storage::SortedSet, see sorted_set.h)
// ---------------------------------------------------------------------------------

using storage::SortedSet;
using ZNode = SortedSet::Node;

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
        source.zset = std::get_if<SortedSet>(&found->second.value);
        source.set = std::get_if<storage::Set>(&found->second.value);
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

// The name TYPE replies with. One case per value type, so a new type does not compile
// until it has a name here (see overloaded.h).
std::string_view type_name(const storage::Entry& entry) {
    return std::visit(storage::overloaded{
        [](const std::string&) { return std::string_view("string"); },
        [](const std::deque<std::string>&) { return std::string_view("list"); },
        [](const storage::Hash&) { return std::string_view("hash"); },
        [](const storage::Set&) { return std::string_view("set"); },
        [](const storage::SortedSet&) { return std::string_view("zset"); },
    }, entry.value);
}

std::string type_command([[maybe_unused]] const std::string& name,
                         [[maybe_unused]] const std::vector<std::string>& arguments,
                         [[maybe_unused]] storage::Database& database) {
    if(arguments.size() != 2) return wrong_argument_count(name);
    auto found = database.find_live(arguments[1]);
    if(found == database.values.end()) return "+none\r\n";
    return "+" + std::string(type_name(found->second)) + "\r\n";
}

// KEYS pattern: every live key matching the glob pattern (see glob_match.h). Like in
// Redis it walks all keys while holding the lock, so it is slow on a big database;
// SCAN does the same work in small steps.
std::string keys_command([[maybe_unused]] const std::string& name,
                         [[maybe_unused]] const std::vector<std::string>& arguments,
                         [[maybe_unused]] storage::Database& database) {
    if(arguments.size() != 2) return wrong_argument_count(name);
    const std::string& pattern = arguments[1];
    const bool everything = pattern == "*";
    std::vector<std::string> keys;
    for(const auto& [key, entry] : database.values){
        if(database.is_expired(entry)) continue;// expired, not deleted yet: skipped, as in Redis
        if(everything || glob_match(pattern, key)) keys.push_back(protocol::encode_bulk_string(key));
    }
    return protocol::encode_array(keys);
}

/*
SCAN cursor [MATCH pattern] [COUNT count] [TYPE type]
Walks Database::key_slots from the last slot down to slot 0, `count` slots per call
(default 10). The cursor is how many slots are still to be walked; 0 starts a new walk,
and a reply with cursor 0 means the walk is complete. As in Redis:
- every key that exists for the whole walk is returned at least once (a key moved into
  a removed key's slot comes from the end, which was walked first, see key_slots);
- a key may be returned twice, and keys added during the walk may or may not appear;
- MATCH and TYPE only filter what the visited slots hold, so a call can return no keys
  and still have a non-zero cursor.
*/
std::string scan_command([[maybe_unused]] const std::string& name,
                         [[maybe_unused]] const std::vector<std::string>& arguments,
                         [[maybe_unused]] storage::Database& database) {
    const std::size_t count = arguments.size();
    if(count < 2) return wrong_argument_count(name);

    std::uint64_t cursor = 0;// an unsigned 64-bit number, like Redis's cursor
    const std::string& cursor_text = arguments[1];
    const auto parsed = std::from_chars(cursor_text.data(), cursor_text.data() + cursor_text.size(), cursor);
    if(cursor_text.empty() || parsed.ec != std::errc{} || parsed.ptr != cursor_text.data() + cursor_text.size()){
        return "-ERR invalid cursor\r\n";
    }

    const std::string* pattern = nullptr;
    std::string type;
    std::int64_t slots_per_call = 10;
    for(std::size_t i = 2; i < count; i += 2){
        const std::string option = uppercase_ascii(arguments[i]);
        if(option == "NOVALUES") return "-ERR NOVALUES option can only be used in HSCAN\r\n";
        if(i + 1 >= count) return "-ERR syntax error\r\n";// every option takes a value
        if(option == "MATCH"){
            pattern = &arguments[i + 1];
            if(*pattern == "*") pattern = nullptr;// matches everything, even "" (as in Redis)
        } else if(option == "COUNT"){
            if(!parse_int64(arguments[i + 1], slots_per_call)) return "-ERR value is not an integer or out of range\r\n";
            if(slots_per_call < 1) return "-ERR syntax error\r\n";
        } else if(option == "TYPE"){
            type = lower_ascii(arguments[i + 1]);// an unknown type just matches nothing, as in Redis
        } else {
            return "-ERR syntax error\r\n";
        }
    }

    // Slots [0, next) are still to be walked.
    const std::size_t slots = database.key_slots.size();
    std::size_t next = (cursor == 0 || cursor > slots) ? slots : static_cast<std::size_t>(cursor);
    std::vector<std::string> keys;
    for(std::int64_t visited = 0; next > 0 && visited < slots_per_call; visited++){
        next--;
        const auto& [key, entry] = *database.key_slots[next];
        if(database.is_expired(entry)) continue;
        if(pattern != nullptr && !glob_match(*pattern, key)) continue;
        if(!type.empty() && type_name(entry) != type) continue;
        keys.push_back(protocol::encode_bulk_string(key));
    }
    return protocol::encode_array({protocol::encode_bulk_string(std::to_string(next)),
                                   protocol::encode_array(keys)});
}

// RANDOMKEY: a random live key, or nil when there is none. O(1) thanks to key_slots.
std::string randomkey_command([[maybe_unused]] const std::string& name,
                              [[maybe_unused]] const std::vector<std::string>& arguments,
                              [[maybe_unused]] storage::Database& database) {
    if(arguments.size() != 1) return wrong_argument_count(name);
    static std::mt19937_64 random_engine{std::random_device{}()};// commands run one at a time
    const auto& slots = database.key_slots;
    // Redis also tries 100 times; only a database of mostly expired keys gets past this.
    for(int attempt = 0; attempt < 100 && !slots.empty(); attempt++){
        const auto* slot = slots[random_engine() % slots.size()];
        if(!database.is_expired(slot->second)) return protocol::encode_bulk_string(slot->first);
    }
    for(const auto* slot : slots){
        if(!database.is_expired(slot->second)) return protocol::encode_bulk_string(slot->first);
    }
    return "$-1\r\n";
}

std::string rename_command([[maybe_unused]] const std::string& name,
                           [[maybe_unused]] const std::vector<std::string>& arguments,
                           [[maybe_unused]] storage::Database& database) {
    if(arguments.size() != 3) return wrong_argument_count(name);
    if(!database.rename(arguments[1], arguments[2])) return "-ERR no such key\r\n";
    return "+OK\r\n";
}

// RENAMENX: like RENAME, but only if the new name does not exist yet (1 renamed, 0 not).
std::string renamenx_command([[maybe_unused]] const std::string& name,
                             [[maybe_unused]] const std::vector<std::string>& arguments,
                             [[maybe_unused]] storage::Database& database) {
    if(arguments.size() != 3) return wrong_argument_count(name);
    if(database.find_live(arguments[1]) == database.values.end()) return "-ERR no such key\r\n";
    if(arguments[1] == arguments[2] ||
       database.find_live(arguments[2]) != database.values.end()) return ":0\r\n";
    database.rename(arguments[1], arguments[2]);
    return ":1\r\n";
}

/*
COPY source destination [DB index] [REPLACE]: 1 copied, 0 not (source missing, or the
destination exists and REPLACE was not given). The copy gets the same deadline.
This server has one database, so only DB 0 is accepted.
*/
std::string copy_command([[maybe_unused]] const std::string& name,
                         [[maybe_unused]] const std::vector<std::string>& arguments,
                         [[maybe_unused]] storage::Database& database) {
    const std::size_t count = arguments.size();
    if(count < 3) return wrong_argument_count(name);
    bool replace = false;
    for(std::size_t i = 3; i < count; i++){
        const std::string option = uppercase_ascii(arguments[i]);
        if(option == "REPLACE"){
            replace = true;
        } else if(option == "DB" && i + 1 < count){
            std::int64_t index = 0;
            if(!parse_int64(arguments[++i], index)) return "-ERR value is not an integer or out of range\r\n";
            if(index != 0) return "-ERR DB index is out of range\r\n";
        } else {
            return "-ERR syntax error\r\n";
        }
    }
    if(arguments[1] == arguments[2]) return "-ERR source and destination objects are the same\r\n";
    return database.copy(arguments[1], arguments[2], replace) ? ":1\r\n" : ":0\r\n";
}

// FLUSHALL / FLUSHDB [ASYNC | SYNC]: delete every key. (One database, so they are the
// same. The deletion is always done at once; ASYNC is accepted for compatibility.)
std::string flush_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    const std::size_t count = arguments.size();
    if(count > 2) return "-ERR syntax error\r\n";
    if(count == 2){
        const std::string mode = uppercase_ascii(arguments[1]);
        if(mode != "ASYNC" && mode != "SYNC") return "-ERR syntax error\r\n";
    }
    database.clear_all();
    return "+OK\r\n";
}

}  // namespace

/*
Every command, with the same facts Redis keeps about it (see command_table.h).
Mark a command that changes data as write: the AOF then logs it automatically, and the
command-table test checks that it survives a restart.
*/
const Command command_table[] = {
//   name            arity  flags               first last step  handler
    {"PING",           -1,  0,                   0,  0,  0,  ping_command},
    {"ECHO",            2,  0,                   0,  0,  0,  echo_command},
    {"SET",            -3,  write,               1,  1,  1,  set_command},
    {"MSET",           -3,  write,               1, -1,  2,  mset_command},
    {"GET",             2,  0,                   1,  1,  1,  get_command},
    {"DEL",            -2,  write,               1, -1,  1,  del_command},
    {"EXISTS",         -2,  0,                   1, -1,  1,  exists_command},
    {"DBSIZE",          1,  0,                   0,  0,  0,  dbsize_command},
    {"MGET",           -2,  0,                   1, -1,  1,  mget_command},
    {"EXPIRE",         -3,  write,               1,  1,  1,  expire_command},
    {"PTTL",            2,  0,                   1,  1,  1,  pttl_command},
    {"TTL",             2,  0,                   1,  1,  1,  ttl_command},
    {"PERSIST",         2,  write,               1,  1,  1,  persist_command},
    {"PEXPIRE",        -3,  write,               1,  1,  1,  pexpire_command},
    {"EXPIREAT",       -3,  write,               1,  1,  1,  expireat_command},
    {"PEXPIREAT",      -3,  write,               1,  1,  1,  pexpireat_command},
    {"PEXPIRETIME",     2,  0,                   1,  1,  1,  pexpiretime_command},
    {"EXPIRETIME",      2,  0,                   1,  1,  1,  expiretime_command},
    {"GETDEL",          2,  write,               1,  1,  1,  getdel_command},
    {"INCR",            2,  write,               1,  1,  1,  incr_command},
    {"DECR",            2,  write,               1,  1,  1,  decr_command},
    {"INCRBY",          3,  write,               1,  1,  1,  incrby_command},
    {"DECRBY",          3,  write,               1,  1,  1,  decrby_command},
    {"LPUSH",          -3,  write | short_aof,   1,  1,  1,  lpush_command},
    {"LRANGE",          4,  0,                   1,  1,  1,  lrange_command},
    {"RPUSH",          -3,  write | short_aof,   1,  1,  1,  rpush_command},
    {"LPOP",           -2,  write | short_aof,   1,  1,  1,  pop_command},
    {"RPOP",           -2,  write | short_aof,   1,  1,  1,  pop_command},
    {"LLEN",            2,  0,                   1,  1,  1,  llen_command},
    {"LINDEX",          3,  0,                   1,  1,  1,  lindex_command},
    {"HSET",           -4,  write | short_aof,   1,  1,  1,  hset_command},
    {"HGET",            3,  0,                   1,  1,  1,  hget_command},
    {"HDEL",           -3,  write | short_aof,   1,  1,  1,  hdel_command},
    {"HLEN",            2,  0,                   1,  1,  1,  hlen_command},
    {"SADD",           -3,  write | short_aof,   1,  1,  1,  sadd_command},
    {"SREM",           -3,  write | short_aof,   1,  1,  1,  srem_command},
    {"SISMEMBER",       3,  0,                   1,  1,  1,  sismember_command},
    {"SCARD",           2,  0,                   1,  1,  1,  scard_command},
    {"SMEMBERS",        2,  0,                   1,  1,  1,  smembers_command},
    {"TYPE",            2,  0,                   1,  1,  1,  type_command},
    {"KEYS",            2,  0,                   0,  0,  0,  keys_command},
    {"SCAN",           -2,  0,                   0,  0,  0,  scan_command},
    {"RANDOMKEY",       1,  0,                   0,  0,  0,  randomkey_command},
    {"TOUCH",          -2,  0,                   1, -1,  1,  exists_command},// same count as EXISTS
    {"UNLINK",         -2,  write,               1, -1,  1,  del_command},// DEL; never lazy here
    {"RENAME",          3,  write | short_aof,   1,  2,  1,  rename_command},
    {"RENAMENX",        3,  write | short_aof,   1,  2,  1,  renamenx_command},
    {"COPY",           -3,  write | short_aof,   1,  2,  1,  copy_command},
    {"FLUSHALL",       -1,  write | all_keys,    0,  0,  0,  flush_command},
    {"FLUSHDB",        -1,  write | all_keys,    0,  0,  0,  flush_command},
    // strings
    {"APPEND",          3,  write | verbatim_aof, 1,  1,  1,  append_command},
    {"STRLEN",          2,  0,                   1,  1,  1,  strlen_command},
    {"GETRANGE",        4,  0,                   1,  1,  1,  getrange_command},
    {"SUBSTR",          4,  0,                   1,  1,  1,  getrange_command},// old name of GETRANGE
    {"SETRANGE",        4,  write | verbatim_aof, 1,  1,  1,  setrange_command},
    {"GETSET",          3,  write,               1,  1,  1,  getset_command},
    {"GETEX",          -2,  write,               1,  1,  1,  getex_command},
    {"SETNX",           3,  write,               1,  1,  1,  setnx_command},
    {"SETEX",           4,  write,               1,  1,  1,  setex_command},
    {"PSETEX",          4,  write,               1,  1,  1,  setex_command},
    {"MSETNX",         -3,  write,               1, -1,  2,  msetnx_command},
    {"INCRBYFLOAT",     3,  write,               1,  1,  1,  incrbyfloat_command},
    {"LCS",            -3,  0,                   1,  2,  1,  lcs_command},
    // lists
    {"LPUSHX",         -3,  write | verbatim_aof, 1,  1,  1,  pushx_command},
    {"RPUSHX",         -3,  write | verbatim_aof, 1,  1,  1,  pushx_command},
    {"LSET",            4,  write | verbatim_aof, 1,  1,  1,  lset_command},
    {"LTRIM",           4,  write | verbatim_aof, 1,  1,  1,  ltrim_command},
    {"LREM",            4,  write | verbatim_aof, 1,  1,  1,  lrem_command},
    {"LINSERT",         5,  write | verbatim_aof, 1,  1,  1,  linsert_command},
    {"LMOVE",           5,  write | verbatim_aof, 1,  2,  1,  lmove_command},
    {"RPOPLPUSH",       3,  write | verbatim_aof, 1,  2,  1,  rpoplpush_command},
    {"LMPOP",          -4,  write | verbatim_aof, 2, -1,  1,  lmpop_command, 1},
    {"LPOS",           -3,  0,                   1,  1,  1,  lpos_command},
    // hashes
    {"HSETNX",          4,  write | verbatim_aof, 1,  1,  1,  hsetnx_command},
    {"HMSET",          -4,  write | verbatim_aof, 1,  1,  1,  hmset_command},
    {"HMGET",          -3,  0,                   1,  1,  1,  hmget_command},
    {"HGETALL",         2,  0,                   1,  1,  1,  hgetall_command},
    {"HKEYS",           2,  0,                   1,  1,  1,  hgetall_command},
    {"HVALS",           2,  0,                   1,  1,  1,  hgetall_command},
    {"HEXISTS",         3,  0,                   1,  1,  1,  hexists_command},
    {"HSTRLEN",         3,  0,                   1,  1,  1,  hstrlen_command},
    {"HINCRBY",         4,  write | verbatim_aof, 1,  1,  1,  hincrby_command},
    {"HINCRBYFLOAT",    4,  write | verbatim_aof, 1,  1,  1,  hincrbyfloat_command},
    {"HGETDEL",        -5,  write | verbatim_aof, 1,  1,  1,  hgetdel_command},
    {"HRANDFIELD",     -2,  0,                   1,  1,  1,  hrandfield_command},
    {"HSCAN",          -3,  0,                   1,  1,  1,  hscan_command},
    // sets
    {"SMISMEMBER",     -3,  0,                   1,  1,  1,  smismember_command},
    {"SMOVE",           4,  write | verbatim_aof, 1,  2,  1,  smove_command},
    {"SPOP",           -2,  write,               1,  1,  1,  spop_command},// logged as SREM
    {"SRANDMEMBER",    -2,  0,                   1,  1,  1,  srandmember_command},
    {"SINTER",         -2,  0,                   1, -1,  1,  set_operation_command},
    {"SUNION",         -2,  0,                   1, -1,  1,  set_operation_command},
    {"SDIFF",          -2,  0,                   1, -1,  1,  set_operation_command},
    {"SINTERSTORE",    -3,  write | verbatim_aof, 1, -1,  1,  set_store_command},
    {"SUNIONSTORE",    -3,  write | verbatim_aof, 1, -1,  1,  set_store_command},
    {"SDIFFSTORE",     -3,  write | verbatim_aof, 1, -1,  1,  set_store_command},
    {"SINTERCARD",     -3,  0,                   2, -1,  1,  sintercard_command, 1},
    {"SSCAN",          -3,  0,                   1,  1,  1,  sscan_command},
    // sorted sets
    {"ZADD",           -4,  write | verbatim_aof, 1,  1,  1,  zadd_command},
    {"ZINCRBY",         4,  write | verbatim_aof, 1,  1,  1,  zadd_command},
    {"ZREM",           -3,  write | verbatim_aof, 1,  1,  1,  zrem_command},
    {"ZCARD",           2,  0,                   1,  1,  1,  zcard_command},
    {"ZSCORE",          3,  0,                   1,  1,  1,  zscore_command},
    {"ZMSCORE",        -3,  0,                   1,  1,  1,  zmscore_command},
    {"ZCOUNT",          4,  0,                   1,  1,  1,  zcount_command},
    {"ZLEXCOUNT",       4,  0,                   1,  1,  1,  zcount_command},
    {"ZRANK",          -3,  0,                   1,  1,  1,  zrank_command},
    {"ZREVRANK",       -3,  0,                   1,  1,  1,  zrank_command},
    {"ZRANGE",         -4,  0,                   1,  1,  1,  zrange_command},
    {"ZREVRANGE",      -4,  0,                   1,  1,  1,  zrange_command},
    {"ZRANGEBYSCORE",  -4,  0,                   1,  1,  1,  zrange_command},
    {"ZREVRANGEBYSCORE", -4, 0,                  1,  1,  1,  zrange_command},
    {"ZRANGEBYLEX",    -4,  0,                   1,  1,  1,  zrange_command},
    {"ZREVRANGEBYLEX", -4,  0,                   1,  1,  1,  zrange_command},
    {"ZRANGESTORE",    -5,  write | verbatim_aof, 1,  2,  1,  zrange_command},
    {"ZREMRANGEBYRANK", 4,  write | verbatim_aof, 1,  1,  1,  zremrange_command},
    {"ZREMRANGEBYSCORE", 4, write | verbatim_aof, 1,  1,  1,  zremrange_command},
    {"ZREMRANGEBYLEX",  4,  write | verbatim_aof, 1,  1,  1,  zremrange_command},
    {"ZPOPMIN",        -2,  write | verbatim_aof, 1,  1,  1,  zpop_command},
    {"ZPOPMAX",        -2,  write | verbatim_aof, 1,  1,  1,  zpop_command},
    {"ZMPOP",          -4,  write | verbatim_aof, 2, -1,  1,  zmpop_command, 1},
    {"ZRANDMEMBER",    -2,  0,                   1,  1,  1,  zrandmember_command},
    {"ZSCAN",          -3,  0,                   1,  1,  1,  zscan_command},
    {"ZUNION",         -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    {"ZINTER",         -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    {"ZDIFF",          -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    {"ZINTERCARD",     -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    // the STORE forms only write their destination, which is all the AOF needs to know
    {"ZUNIONSTORE",    -4,  write | verbatim_aof, 1,  1,  1,  zset_operation_command},
    {"ZINTERSTORE",    -4,  write | verbatim_aof, 1,  1,  1,  zset_operation_command},
    {"ZDIFFSTORE",     -4,  write | verbatim_aof, 1,  1,  1,  zset_operation_command},
};

const Command* find_command(std::string_view name) {
    // Built once, on first use (thread-safe for a function-local static).
    static const std::unordered_map<std::string_view, const Command*> by_name = [] {
        std::unordered_map<std::string_view, const Command*> map;
        for (const Command& command : command_table) map.emplace(command.name, &command);
        return map;
    }();
    const auto found = by_name.find(name);
    return found == by_name.end() ? nullptr : found->second;
}

std::vector<std::string> command_keys(const Command& command, const std::vector<std::string>& arguments) {
    std::vector<std::string> keys;
    if (command.numkeys_index > 0) {// "numkeys key [key ...]"
        const std::size_t at = static_cast<std::size_t>(command.numkeys_index);
        std::size_t key_count = 0;
        if (at >= arguments.size()) return keys;
        const std::string& text = arguments[at];
        if (std::from_chars(text.data(), text.data() + text.size(), key_count).ec != std::errc{}) return keys;
        for (std::size_t i = at + 1; i <= at + key_count && i < arguments.size(); i++) keys.push_back(arguments[i]);
        return keys;
    }
    if (command.first_key <= 0) return keys;
    const std::size_t last = command.last_key < 0 ? arguments.size() - 1
                                                  : static_cast<std::size_t>(command.last_key);
    for (std::size_t i = static_cast<std::size_t>(command.first_key);
         i <= last && i < arguments.size(); i += static_cast<std::size_t>(command.key_step)) {
        keys.push_back(arguments[i]);
    }
    return keys;
}

std::span<const Command> all_commands() {
    return command_table;
}

std::string execute_command(const std::vector<std::string>& arguments,
                            storage::Database& database) {
    if (arguments.empty()) {
        return "-ERR empty command\r\n";
    }

    const std::string name = uppercase_ascii(arguments[0]);

    const Command* command = find_command(name);
    if (command == nullptr) return "-ERR unknown command\r\n";
    // Redis checks the argument count from the table before running the command.
    const auto count = static_cast<int>(std::min<std::size_t>(arguments.size(), 1u << 30));
    if ((command->arity > 0 && count != command->arity) || (command->arity < 0 && count < -command->arity)) {
        return wrong_argument_count(name);
    }
    return command->handler(name, arguments, database);
}
}  // namespace commands
