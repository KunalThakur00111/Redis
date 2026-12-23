// Sets: SADD, SREM, SPOP, SINTER, SUNION, SDIFF, SSCAN, ...

#include "helpers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Sets
// ---------------------------------------------------------------------------------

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


}  // namespace commands
