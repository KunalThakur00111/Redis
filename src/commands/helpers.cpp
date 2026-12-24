#include "helpers.h"

namespace commands {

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

// Redis never keeps an empty list, hash or set: the key goes with its last element.
void delete_if_empty(storage::Database& database, const std::string& key) {
    auto found = database.values.find(key);
    if (found == database.values.end()) return;
    const bool empty = storage::visit_value(storage::overloaded{
        [](const std::string&) { return false; },
        [](const List& list) { return list.empty(); },
        [](const storage::Hash& hash) { return hash.empty(); },
        [](const storage::Set& set) { return set.empty(); },
        [](const storage::SortedSet& zset) { return zset.empty(); },
    }, found->second.value);
    if (empty) database.erase_entry(found);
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

/*
What the AOF logs after EXPIRE, PEXPIRE, EXPIREAT, PEXPIREAT or GETEX EX/PX/EXAT/PXAT
gave `key` the deadline `deadline_ms` (`set`: the key existed), the way Redis propagates
them: "PEXPIREAT key <ms>", an absolute time, so replaying it later gives the same
deadline; "DEL key" if the deadline had already passed and the key was deleted; nothing
if there was no such key. Without this the AOF logged the key's whole value (a big list
got fully rewritten by one EXPIRE), and a replica should get this short command too.
*/
void log_deadline(storage::Database& database, const std::string& key, bool set, std::int64_t deadline_ms) {
    if (database.loading) return;
    if (!set) {
        database.log_instead.push_back({});
    } else if (database.values.find(key) != database.values.end()) {
        database.log_instead.push_back({"PEXPIREAT", key, std::to_string(deadline_ms)});
    } else {
        database.log_instead.push_back({"DEL", key});
    }
}


}  // namespace commands
