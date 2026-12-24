#pragma once

#include <string>
#include <unordered_map>
#include <cstdint>
#include <optional>
#include <chrono>
#include <cstddef>
#include <vector>
#include <deque>
#include <variant>
#include <unordered_set>
#include <memory>
#include <limits>
#include <type_traits>

#include "key_table.h"
#include "sorted_set.h"

namespace storage {

// A Redis hash maps field names to string values.
using Hash = KeyTable<std::string>;// grows step by step, see key_table.h

// A set contains unique string members; members do not have values.
using Set = KeyTable<NoValue>;// the members are the keys

// HGET must distinguish a missing field from a key holding the wrong data type.
struct HashGetResult{
    bool wrong_type;
    std::optional<std::string> value;
};

// A pop needs to distinguish a missing key from a wrong-type key.
// An existing list with count 0 is also different from a missing key.
struct ListPopResult{
    bool wrong_type;
    bool found;
    std::vector<std::string> elements;
};

/*
A value kept in its own heap allocation, so the variant below holds only a pointer for
it. std::deque alone is 80 bytes and a SortedSet 88, and a variant is as big as its
biggest type: every key paid for them, even plain strings. With the big types boxed,
the variant shrinks from 96 to 40 bytes (measured with 1M keys of 100 bytes: 298 MB of
memory before, 252 MB after). Strings, the most common type, stay inline.
It copies like the value itself (a deep copy), and converts from a T, so
Entry{Hash{}, ...} still works. Read it through value_if() / visit_value() below.
*/
template<class T>
class Box {
    std::unique_ptr<T> value_;
public:
    Box() : value_(std::make_unique<T>()) {}
    Box(T value) : value_(std::make_unique<T>(std::move(value))) {}// implicit on purpose
    Box(const Box& other) : value_(std::make_unique<T>(*other.value_)) {}
    Box& operator=(const Box& other) { value_ = std::make_unique<T>(*other.value_); return *this; }
    Box(Box&&) noexcept = default;
    Box& operator=(Box&&) noexcept = default;
    T& get() { return *value_; }
    const T& get() const { return *value_; }
};

template<class T> T& unbox(T& value) { return value; }
template<class T> const T& unbox(const T& value) { return value; }
template<class T> T& unbox(Box<T>& value) { return value.get(); }
template<class T> const T& unbox(const Box<T>& value) { return value.get(); }

template<class T> struct Unboxed { using type = T; };
template<class T> struct Unboxed<Box<T>> { using type = T; };

using Value = std::variant<Box<std::deque<std::string>>, std::string, Box<Hash>, Box<Set>, Box<SortedSet>>;

// Like std::get_if<T>(&value), for T stored directly or in a Box.
template<class T>
T* value_if(Value& value) {
    if constexpr (std::is_same_v<T, std::string>) return std::get_if<std::string>(&value);
    else {
        auto* boxed = std::get_if<Box<T>>(&value);
        return boxed ? &boxed->get() : nullptr;
    }
}
template<class T>
const T* value_if(const Value& value) {
    if constexpr (std::is_same_v<T, std::string>) return std::get_if<std::string>(&value);
    else {
        const auto* boxed = std::get_if<Box<T>>(&value);
        return boxed ? &boxed->get() : nullptr;
    }
}

// Like std::visit(visitor, value), but the visitor gets the value itself, never a Box.
template<class Visitor, class V>
decltype(auto) visit_value(Visitor&& visitor, V&& value) {
    return std::visit([&](auto&& held) -> decltype(auto) { return visitor(unbox(held)); },
                      std::forward<V>(value));
}

/*
Used like std::optional<std::int64_t>, but 8 bytes instead of 16 (the optional's flag
is padded to 8 bytes): the smallest int64 means "no expiry". A deadline of exactly that
value (PEXPIREAT -9223372036854775808) is stored one millisecond later; both are far
in the past, so the key expires either way.
*/
class Expiry {
    static constexpr std::int64_t none_ = std::numeric_limits<std::int64_t>::min();
    std::int64_t ms_ = none_;
public:
    constexpr Expiry() = default;
    constexpr Expiry(std::nullopt_t) {}
    constexpr Expiry(std::int64_t ms) : ms_(ms == none_ ? none_ + 1 : ms) {}
    constexpr Expiry(const std::optional<std::int64_t>& ms) : Expiry() { if (ms) *this = Expiry(*ms); }
    constexpr bool has_value() const { return ms_ != none_; }
    constexpr explicit operator bool() const { return has_value(); }
    constexpr std::int64_t operator*() const { return ms_; }
    constexpr void reset() { ms_ = none_; }
    friend constexpr bool operator==(const Expiry&, const Expiry&) = default;
};

struct Entry{
    Value value;
    Expiry expires_at_ms;// store expiry in absolute unix millisecond
    std::size_t key_slot = 0;// this key's position in Database::key_slots (set by insert_entry())
};

struct Database {
    using Values = KeyTable<Entry>;// grows step by step, see key_table.h
    Values values;

    /*
    Every key once, in no particular order, so SCAN can walk the keys with a plain
    number as its cursor and RANDOMKEY can pick one in O(1). (std::unordered_map
    reorders everything when it grows, so its own order cannot be resumed later.)
    Each slot points at the key's node in `values`; nodes never move, even when the
    map grows. A removed key's slot is filled with the LAST slot's key (like
    expiring_keys), and SCAN walks from the last slot down to slot 0, so the moved key
    was either visited already or is still ahead: none is skipped (see scan_command()).
    Only insert_entry(), erase_entry(), clear_all() and rename() change it, so keys
    must be added and removed only through them.
    */
    // A deque, not a vector: a vector copies itself to grow (a 6 ms pause at 2 million keys).
    std::deque<Values::value_type*> key_slots;

    Database() = default;
    // key_slots points into `values`: a copy would point into the original. Moving is
    // fine, because the nodes move along with the map.
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) = default;
    Database& operator=(Database&&) = default;

    // Add a key (if it is not there yet) and give it a slot. Like values.emplace().
    std::pair<Values::iterator, bool> insert_entry(const std::string& key, Entry entry) {
        auto inserted = values.emplace(key, std::move(entry));
        if (inserted.second) {
            inserted.first->second.key_slot = key_slots.size();
            key_slots.push_back(&*inserted.first);
        }
        return inserted;
    }

    // FLUSHALL / FLUSHDB: remove every key, with its expiry and slot.
    void clear_all() {
        values.clear();
        key_slots.clear();
        expiring_keys.clear();
        expiry_positions.clear();
        expiry_cursor = 0;
    }

    // True if the deadline has passed (never while loading). Unlike find_live(), it
    // deletes nothing, so it is safe while walking over all keys (KEYS, SCAN).
    bool is_expired(const Entry& entry) const {
        if (!entry.expires_at_ms || loading) return false;
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return *entry.expires_at_ms <= now_ms;
    }

    // (a deque and a KeyTable, so that growing never pauses: see key_slots and key_table.h)
    std::deque<std::string> expiring_keys;// only keeping keys that have an expiry 
    KeyTable<std::size_t> expiry_positions;// there positions, expiring_keys[expiry_positions[key]] == key// there positions, expiring_keys[expiry_positions[key]] == key
    std::size_t expiry_cursor=0;

    /*
    Expiry follows the same rules as real Redis, so that replaying the AOF always
    rebuilds exactly the data that was in memory:
    - loading: true while the AOF is replayed. Nothing expires then: replay applies
      the file exactly as written, whatever the clock says. Expired keys are removed
      after loading, like any other expired key.
    - expired_keys: every key deleted BECAUSE ITS TIME RAN OUT (not DEL, PERSIST, SET
      ...) is added here. The AOF writes "DEL key" for each one, before the record of
      the command that caused it, so the file keeps the same order as memory.
    */
    bool loading = false;
    std::vector<std::string> expired_keys;
    // false when nothing reads a command's arguments after it has run (the server
    // without an AOF): then SET moves its value into the key instead of copying it.
    // true by default, because the AOF logs the arguments after the command.
    bool keep_arguments = true;
    // A command whose effect cannot be replayed by running it again (SPOP picks random
    // members) puts here the commands that do replay it ("SREM key m1 m2"); the AOF logs
    // those instead of the command, then clears this. An empty entry logs nothing (GETEX
    // without options changes nothing, so it must not log the key's whole value).
    std::vector<std::vector<std::string>> log_instead;

    // Add a key to the expiry index once.
    void track_expiry(const std::string& key) {
        if (expiry_positions.find(key) != expiry_positions.end()) return;
        expiry_positions.emplace(key, expiring_keys.size());
        expiring_keys.push_back(key);
    }

    // Remove a key by replacing its slot with the last indexed key.
    void untrack_expiry(const std::string& key) {
        auto position = expiry_positions.find(key);
        if (position == expiry_positions.end()) return;

        const std::size_t index = position->second;
        const std::size_t last_index = expiring_keys.size() - 1;
        if (index != last_index) {
            expiring_keys[index] = expiring_keys[last_index];
            expiry_positions[expiring_keys[index]] = index;
        }
        expiring_keys.pop_back();
        expiry_positions.erase(position);
    }

    // Remove the map entry and its expiry-index entry together.
    void erase_entry(Values::iterator found) {
        untrack_expiry(found->first);
        // its slot gets the last slot's key (see key_slots)
        const std::size_t slot = found->second.key_slot;
        key_slots[slot] = key_slots.back();
        key_slots[slot]->second.key_slot = slot;
        key_slots.pop_back();
        values.erase(found);
    }
    
    auto find_live(const std::string& key){// actually the return type is Values::iterator
        auto found = values.find(key);
        if(found==values.end() || !found->second.expires_at_ms){
            return found;
        }
        if(loading) return found;// replay never expires a key (see loading above)
        
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        
        if(*found->second.expires_at_ms<=now_ms){
            erase_entry(found);
            expired_keys.push_back(key);// the AOF logs "DEL key" for this expiry
            return values.end();
        }
        return found;
    }

    /*
    The background sweep, like Redis's activeExpireCycle(): check keys_per_batch keys
    with an expiry; if more than 10% of them had expired, there are probably many more,
    so check the next batch straight away. Stop when a batch finds 10% or fewer, after
    one full pass over expiring_keys, or after max_expire_time, because the caller holds
    the database lock and every client waits meanwhile. (Deleting a key costs about
    0.5 us, so 2 ms is about 3,900 deletions.)
    */
    static constexpr auto max_expire_time = std::chrono::milliseconds(2);

    void expire_some(std::size_t keys_per_batch) {
        const auto started = std::chrono::steady_clock::now();
        const std::size_t one_pass = expiring_keys.size();
        std::size_t checked_in_total = 0;

        while (true) {
            std::size_t checked = 0;
            std::size_t expired = 0;
            const std::size_t check_this_turn = keys_per_batch < expiring_keys.size() ? keys_per_batch : expiring_keys.size();
            while (checked < check_this_turn && !expiring_keys.empty()) {
                if (expiry_cursor >= expiring_keys.size()) {
                    expiry_cursor = 0;
                }

                const std::string key = expiring_keys[expiry_cursor];
                const std::size_t size_before = expiring_keys.size();

                find_live(key);

                if (expiring_keys.size() == size_before) {
                    expiry_cursor++;
                } else {
                    expired++;
                }
                checked++;
            }

            checked_in_total += checked;
            if (checked == 0 || expired * 10 <= checked) return;// 10% or fewer expired
            if (checked_in_total >= one_pass) return;
            if (std::chrono::steady_clock::now() - started >= max_expire_time) return;
        }
    }

    bool expires_at(const std::string& key, std::int64_t deadline_ms){
        auto found = find_live(key);
        if(found == values.end()){
            return false;
        }
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        if(deadline_ms<=now_ms && !loading){// while loading, keep it (see loading above)
            erase_entry(found);
        }
        else{
            found->second.expires_at_ms=deadline_ms;
            track_expiry(key);
        }
        return true;
    }

    // `value` by value: SET passes its argument with std::move() when it may (see
    // keep_arguments), so a big value is not copied at all.
    void set(const std::string& key, std::string value, const std::optional<std::int64_t>& deadline_ms = std::nullopt){
        untrack_expiry(key);
        auto found = values.find(key);
        if(found == values.end()){
            found = insert_entry(key, Entry{std::move(value), deadline_ms}).first;
        } else {
            found->second.value = std::move(value);// keeps its slot in key_slots
            found->second.expires_at_ms = deadline_ms;
        }
        if(deadline_ms){
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();

            if (*deadline_ms <= now_ms && !loading) {// while loading, keep it (see loading above)
                erase_entry(found);
            } else {
                track_expiry(key);
            }
        }
    }

    std::int64_t pttl(const std::string& key){
        auto found = values.find(key);
        if(found == values.end()){
            return -2;
        }

        if(!found->second.expires_at_ms){
            return -1;
        }

        auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        const std::int64_t remaining = *found->second.expires_at_ms - now_ms;

        if(remaining > 0){
            return remaining;
        }

        erase_entry(found);
        expired_keys.push_back(key);// the AOF logs "DEL key" for this expiry
        return -2;
    }

    bool persist(const std::string& key){
        auto found = find_live(key);
        if(found == values.end()) return 0;
        if(!found->second.expires_at_ms) return 0;

        untrack_expiry(key);
        found->second.expires_at_ms.reset();
        return 1;
    }

    std::int64_t pexpiretime(const std::string& key) {
        auto found = find_live(key);
        if (found == values.end()) return -2;
        if (!found->second.expires_at_ms) return -1;
        return *found->second.expires_at_ms;
    }

    bool erase_live(const std::string& key){
        auto found = find_live(key);
        if(found == values.end()){
            return false;
        }
        erase_entry(found);
        return true;
    }

    /*
    RENAME: the value and its deadline move to `to`, replacing whatever `to` held.
    The node itself is moved (extract + insert), so its slot in key_slots stays valid.
    Returns false if `from` does not exist.
    */
    bool rename(const std::string& from, const std::string& to) {
        auto source = find_live(from);
        if (source == values.end()) return false;
        if (from == to) return true;
        auto target = find_live(to);
        if (target != values.end()) erase_entry(target);
        untrack_expiry(from);
        auto node = values.extract(source);
        node.key() = to;
        auto moved = values.insert(std::move(node)).position;
        if (moved->second.expires_at_ms) track_expiry(to);
        return true;
    }

    // COPY: `to` gets a copy of `from`'s value and deadline. False (nothing copied) if
    // `from` is missing, or `to` exists and replace is false.
    bool copy(const std::string& from, const std::string& to, bool replace) {
        auto source = find_live(from);
        if (source == values.end()) return false;
        auto target = find_live(to);
        if (target != values.end()) {
            if (!replace) return false;
            erase_entry(target);// other keys' iterators stay valid, `source` included
        }
        Entry copied{source->second.value, source->second.expires_at_ms};
        insert_entry(to, std::move(copied));
        if (source->second.expires_at_ms) track_expiry(to);
        return true;
    }

    std::optional<std::size_t> lpush(const std::string& key, const std::string& element){
        auto found = find_live(key);

        if(found == values.end()){
            insert_entry(key, Entry{std::deque<std::string>{element},std::nullopt});
            return 1;
        }

        auto* list = value_if<std::deque<std::string>>(found->second.value);
        if(list == nullptr) return std::nullopt;
        list->push_front(element);
        return list->size();
    }

    std::optional<std::vector<std::string>> lrange(const std::string& key, std::int64_t start, std::int64_t stop){
        auto found = find_live(key);
        if(found == values.end()) return std::vector<std::string>{};

        auto *ptr = value_if<std::deque<std::string>>(found->second.value);
        if(ptr == nullptr){
            return std::nullopt;
        }

        std::vector<std::string> lists;
        std::int64_t size = static_cast<std::int64_t>(ptr->size());

        if(start < 0) start += size;
        if(stop < 0 ) stop += size; 

        if(start < 0) start = 0;
        if(stop < 0 || start >= size || start > stop) return lists;
        if(stop >= size) stop = size - 1;

        for(std::int64_t i = start; i <= stop; i++){
            lists.emplace_back((*ptr)[static_cast<std::size_t>(i)]);
        }
        return lists;
    }

    std::optional<std::size_t> rpush(const std::string& key, const std::string& element){
        auto found = find_live(key);

        if(found == values.end()){
            insert_entry(key, Entry{std::deque<std::string>{element}, std::nullopt});
            return 1;
        }

        auto* list = value_if<std::deque<std::string>>(found->second.value);
        if(list == nullptr) return std::nullopt;

        list->push_back(element);
        return list->size();
    }

    ListPopResult pop_list(const std::string& key, std::size_t count, bool from_left){
        auto found = find_live(key);
        if(found == values.end()) return {false, false, {}};

        auto* list = value_if<std::deque<std::string>>(found->second.value);
        if(list == nullptr) return {true, true, {}};

        ListPopResult result{false, true, {}};
        const std::size_t number = count < list->size() ? count : list->size();
        result.elements.reserve(number);

        // Copy the selected elements in the order Redis will return them.
        for(std::size_t i = 0; i < number; i++){
            if(from_left){
                result.elements.push_back((*list)[i]);
            } else {
                result.elements.push_back((*list)[list->size() - 1 - i]);
            }
        }

        // Remove them only after the result has been constructed.
        for(std::size_t i = 0; i < number; i++){
            if(from_left){
                list->pop_front();
            } else {
                list->pop_back();
            }
        }

        // This also removes the key from the expiry index, if it had a TTL.
        if(list->empty()) erase_entry(found);

        return result;
    }

    std::optional<std::size_t> llen(const std::string& key){
        auto found = find_live(key);
        if(found == values.end()) return std::size_t{0};

        auto* list = value_if<std::deque<std::string>>(found->second.value);
        if(list == nullptr) return std::nullopt;

        return list->size();
    }

    std::optional<bool> hset(const std::string& key, const std::string& field,
                         const std::string& value){
        auto found = find_live(key);

        // Create a hash if the key does not exist.
        if(found == values.end()){
            found = insert_entry(key, Entry{Hash{}, std::nullopt}).first;
        }

        auto* hash = value_if<Hash>(found->second.value);
        if(hash == nullptr) return std::nullopt; // Wrong data type.

        // second is true for a new field and false when an existing field was replaced.
        auto result = hash->insert_or_assign(field, value);
        return result.second;
    }

    HashGetResult hget(const std::string& key, const std::string& field){
        auto found = find_live(key);
        if(found == values.end()) return {false, std::nullopt};

        auto* hash = value_if<Hash>(found->second.value);
        if(hash == nullptr) return {true, std::nullopt};

        auto field_found = hash->find(field);
        if(field_found == hash->end()) return {false, std::nullopt};

        return {false, field_found->second};
    }

    std::optional<bool> hdel(const std::string& key, const std::string& field){
        auto found = find_live(key);
        if(found == values.end()) return false;

        auto* hash = value_if<Hash>(found->second.value);
        if(hash == nullptr) return std::nullopt;

        const bool removed = hash->erase(field) != 0;

        // Redis removes the key when its hash has no fields left.
        if(removed && hash->empty()) erase_entry(found);

        return removed;
    }

    std::optional<std::size_t> hlen(const std::string& key){
        auto found = find_live(key);
        if(found == values.end()) return std::size_t{0};

        auto* hash = value_if<Hash>(found->second.value);
        if(hash == nullptr) return std::nullopt;

        return hash->size();
    }
    
    std::optional<bool> sadd(const std::string& key, const std::string& member){
        auto found = find_live(key);

        if(found == values.end()){
            // The first member creates both the set and its Redis key.
            insert_entry(key, Entry{Set{member}, std::nullopt});
            return true;
        }

        auto* set = value_if<Set>(found->second.value);
        if(set == nullptr) return std::nullopt;
 
        // insert returns false when this member was already present.
        return set->insert(member).second;
        
        /*
        set->insert(member) gives two things:
        1) .first gives Iterator pointing to the member in the set
        2) .second gives bool: true if newly inserted, false if already present
        */
    }

    std::optional<bool> srem(const std::string& key, const std::string& member){
        auto found = find_live(key);
        if(found == values.end()) return false;

        auto* set = value_if<Set>(found->second.value);
        if(set == nullptr) return std::nullopt;

        const bool removed = set->erase(member) != 0;

        // Redis removes the key when its final member is removed.
        if(removed && set->empty()) erase_entry(found);

        return removed;
    }

    std::optional<bool> sismember(const std::string& key, const std::string& member){
        auto found = find_live(key);
        if(found == values.end()) return false;

        auto* set = value_if<Set>(found->second.value);
        if(set == nullptr) return std::nullopt;

        return set->find(member) != set->end();
    }

    std::optional<std::size_t> scard(const std::string& key){
        auto found = find_live(key);
        if(found == values.end()) return std::size_t{0};

        auto* set = value_if<Set>(found->second.value);
        if(set == nullptr) return std::nullopt;

        return set->size();
    }

    std::optional<std::vector<std::string>> smembers(const std::string& key){
        auto found = find_live(key);
        if(found == values.end()) return std::vector<std::string>{};

        auto* set = value_if<Set>(found->second.value);
        if(set == nullptr) return std::nullopt;

        std::vector<std::string> members;
        members.reserve(set->size());

        // A set has no defined order, so this order must not be relied upon.
        for(const auto& member : *set){
            members.push_back(member);
        }

        return members;
    }

};
}  // namespace storage
