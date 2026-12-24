// Strings: SET, GET, the INCR family, APPEND, GETRANGE, SETRANGE, GETEX, LCS, ...

#include "helpers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------------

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

    // Moved when nothing reads the arguments afterwards (see Database::keep_arguments):
    // a 1 MB value is then not copied. const_cast is safe: execute_command() gets the
    // server's own, non-const argument vector.
    std::string value = database.keep_arguments ? arguments[2]
                                                : std::move(const_cast<std::string&>(arguments[2]));
    if (expire) {
        database.set(arguments[1], std::move(value), deadline_ms);
    } else if (keep_ttl && exists && found->second.expires_at_ms) {
        const std::int64_t kept = *found->second.expires_at_ms;
        database.set(arguments[1], std::move(value), kept);
    } else {
        database.set(arguments[1], std::move(value));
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
    if (value == nullptr) {
        log_deadline(database, arguments[1], false, 0);// no key: log nothing
        return "$-1\r\n";
    }

    std::int64_t deadline = 0;
    if (expire) {
        const std::string error = expire_deadline(*expire, unit, "getex", deadline);
        if (!error.empty()) return error;
    }
    const std::string reply = protocol::encode_bulk_string(*value);
    if (expire) {
        database.expires_at(arguments[1], deadline);// a past EXAT/PXAT deletes the key
        log_deadline(database, arguments[1], true, deadline);
    } else if (persist) {
        database.persist(arguments[1]);
        if (!database.loading) database.log_instead.push_back({"PERSIST", arguments[1]});
    } else if (!database.loading) {
        database.log_instead.push_back({});// no option: nothing changed, log nothing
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


}  // namespace commands
