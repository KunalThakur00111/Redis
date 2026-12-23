// HyperLogLog: PFADD, PFCOUNT, PFMERGE

#include "helpers.h"
#include "../storage/hyperloglog.h"

namespace commands {

// ---------------------------------------------------------------------------------
// HyperLogLog: PFADD, PFCOUNT, PFMERGE, on strings in Redis's own format (see
// storage/hyperloglog.h). Same checks, order and replies as Redis's pfaddCommand() etc.
// ---------------------------------------------------------------------------------

/*
The HyperLogLog at `key`: nullptr if missing; error set to the reply if the key holds
another type ("-WRONGTYPE Operation...") or a string that is not a HyperLogLog
("-WRONGTYPE Key is not a valid HyperLogLog string value.").
*/
std::string* find_hll(storage::Database& database, const std::string& key, std::string& error) {
    bool wrong_type = false;
    std::string* value = find_value<std::string>(database, key, wrong_type);
    if (wrong_type) error = wrong_type_error;
    else if (value != nullptr && !storage::hll::is_valid(*value)) error = storage::hll::not_hll_error;
    return error.empty() ? value : nullptr;
}

// PFADD key [element ...]: 1 if a register changed (or the key was created), else 0.
std::string pfadd_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::string error;
    std::string* value = find_hll(database, arguments[1], error);
    if (!error.empty()) return error;
    int updated = 0;
    if (value == nullptr) {
        value = &create_value<std::string>(database, arguments[1]);
        *value = storage::hll::create();
        updated++;
    }
    for (std::size_t i = 2; i < arguments.size(); i++) {
        const int result = storage::hll::add(*value, arguments[i]);
        if (result == -1) {
            // A corrupted HyperLogLog: Redis replies with the error but keeps the elements
            // added before it. To keep those after a restart too, the AOF gets the whole
            // value (KEEPTTL keeps the key's expiry).
            if (updated && !database.loading) database.log_instead.push_back({"SET", arguments[1], *value, "KEEPTTL"});
            return storage::hll::invalid_error;
        }
        updated += result;
    }
    if (updated) storage::hll::cache_invalidate(*value);
    return updated ? ":1\r\n" : ":0\r\n";
}

/*
PFCOUNT key [key ...]. With one key, the count is cached in the string's header, as
Redis does: then the string changes even though PFCOUNT is a read command, so the AOF
logs this PFCOUNT (Database::log_instead) and replay rebuilds the same bytes. With
several keys it counts their union and changes nothing.
*/
std::string pfcount_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    std::string error;
    if (arguments.size() > 2) {
        std::vector<unsigned char> max(storage::hll::registers, 0);
        for (std::size_t i = 1; i < arguments.size(); i++) {
            const std::string* value = find_hll(database, arguments[i], error);
            if (!error.empty()) return error;
            if (value == nullptr) continue;// a missing key is an empty HyperLogLog
            if (!storage::hll::merge(max.data(), *value)) return storage::hll::invalid_error;
        }
        return protocol::encode_integer(static_cast<std::int64_t>(storage::hll::count_raw(max.data())));
    }
    std::string* value = find_hll(database, arguments[1], error);
    if (!error.empty()) return error;
    if (value == nullptr) return ":0\r\n";
    if (storage::hll::cache_valid(*value)) {
        return protocol::encode_integer(static_cast<std::int64_t>(storage::hll::cache_get(*value)));
    }
    bool invalid = false;
    const std::uint64_t count = storage::hll::count(*value, invalid);
    if (invalid) return storage::hll::invalid_error;
    storage::hll::cache_put(*value, count);
    if (!database.loading) database.log_instead.push_back({"PFCOUNT", arguments[1]});
    return protocol::encode_integer(static_cast<std::int64_t>(count));
}

/*
PFMERGE destkey [sourcekey ...]: destkey becomes the union of itself and the sources.
It is dense if any input is dense; otherwise sparse, built register by register the
way Redis builds it, so the bytes match.
*/
std::string pfmerge_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    std::vector<unsigned char> max(storage::hll::registers, 0);
    bool use_dense = false;
    std::string error;
    for (std::size_t i = 1; i < arguments.size(); i++) {
        const std::string* value = find_hll(database, arguments[i], error);
        if (!error.empty()) return error;
        if (value == nullptr) continue;
        if (storage::hll::encoding(*value) == storage::hll::dense) use_dense = true;
        if (!storage::hll::merge(max.data(), *value)) return storage::hll::invalid_error;
    }
    std::string* destination = find_hll(database, arguments[1], error);// checked above
    if (destination == nullptr) {
        destination = &create_value<std::string>(database, arguments[1]);
        *destination = storage::hll::create();
    }
    if (use_dense && !storage::hll::to_dense(*destination)) return storage::hll::invalid_error;
    if (use_dense) storage::hll::dense_pack(max.data(), storage::hll::bytes(*destination) + storage::hll::header_size);
    for (int i = 0; i < storage::hll::registers && !use_dense; i++) {
        if (max[i] != 0) {
            if (storage::hll::encoding(*destination) == storage::hll::dense) {
                storage::hll::dense_set(storage::hll::bytes(*destination) + storage::hll::header_size, i, max[i]);
            } else {
                storage::hll::sparse_set(*destination, i, max[i]);
            }
        }
    }
    storage::hll::cache_invalidate(*destination);
    return "+OK\r\n";
}


}  // namespace commands
