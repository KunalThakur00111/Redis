// Hashes: HSET, HGET, HDEL, HINCRBY, HRANDFIELD, HSCAN, ...

#include "helpers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Hashes
// ---------------------------------------------------------------------------------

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


}  // namespace commands
