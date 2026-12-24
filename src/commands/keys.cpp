// Keys and the server: DEL, EXISTS, the EXPIRE family, TYPE, KEYS, SCAN, RENAME, COPY, FLUSHALL, PING, ...

#include "helpers.h"

namespace commands {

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

    const bool set = database.expires_at(arguments[1], deadline_ms);
    log_deadline(database, arguments[1], set, deadline_ms);
    return protocol::encode_integer(set ? 1 : 0);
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

    const bool set = database.expires_at(arguments[1], deadline_ms);
    log_deadline(database, arguments[1], set, deadline_ms);
    return protocol::encode_integer(set ? 1 : 0);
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
    const bool set = database.expires_at(arguments[1], deadline_ms);
    log_deadline(database, arguments[1], set, deadline_ms);
    return protocol::encode_integer(set ? 1 : 0);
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

    const bool set = database.expires_at(arguments[1], deadline_ms);
    log_deadline(database, arguments[1], set, deadline_ms);
    return protocol::encode_integer(set ? 1 : 0);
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

// The name TYPE replies with. One case per value type, so a new type does not compile
// until it has a name here (see overloaded.h).
std::string_view type_name(const storage::Entry& entry) {
    return storage::visit_value(storage::overloaded{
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


}  // namespace commands
