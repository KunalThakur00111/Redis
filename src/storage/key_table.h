#pragma once

#include <cstddef>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace storage {

/*
A hash table from string keys to Values that grows a little at a time, like Redis's
dict (dict.c). It is used for the keyspace (Database::values), the expiry index, and
inside big values: hashes (Hash), sets (Set, with NoValue: then an element is just its
key) and the member index of sorted sets (with std::string_view keys).

Why not std::unordered_map: when it grows it rehashes every key at once. Measured with
one client adding new keys: the server stopped for 30 ms at 350,000 keys, 64 ms at
700,000, 139 ms at 1.4 million and 307 ms at 2.9 million, while every other client
waited. Redis never paused more than about 2 ms.

How growing works here (Redis's incremental rehashing):
  - there are two bucket arrays. Normally only tables_[0] is used.
  - when it holds as many keys as it has buckets, tables_[1] is allocated with twice
    as many buckets as keys, and the table is "rehashing".
  - while rehashing, every insert first moves the keys of a couple of old buckets to
    the new array (rehash_step()). New keys go straight to the new array, and a lookup
    looks in both. When the old array is empty it is freed and the new one becomes
    tables_[0].
  - bucket arrays come from calloc(): for a big array the C library maps fresh pages
    from the kernel, which are zero already, so allocating 50 MB costs microseconds
    instead of zero-filling it all at once (std::unordered_map does that: 16 ms for
    6 million buckets).
So no single insert moves more than a few buckets' keys.

Each key lives in its own node, which never moves while it is in the table, so
pointers to an element (Database::key_slots) stay valid. Iterators stay valid when
other keys are erased; an insert may move nodes between the two arrays, so as with
std::unordered_map, do not keep iterating across an insert (dereferencing a kept
iterator is fine: it points at the node). erase(iterator) never rehashes, so erasing
while iterating works. erase() and extract() find the node from its hash, so they work
with an iterator kept across an insert too.
erase(key) shrinks the table, step by step in the same way, when fewer than 1 in 8
buckets is used (Redis shrinks its dicts too). Without that, a set emptied by SPOP kept
all its buckets, and picking a random member had to walk the whole table (SPOP's p99
was 5.8 ms in redis-benchmark). So do not erase(key) while iterating the same table.
*/
struct NoValue {};// KeyTable<NoValue>: a set of keys

template<class Value, class Key = std::string>
class KeyTable {
    struct Node;

public:
    static constexpr bool is_set = std::is_same_v<Value, NoValue>;
    using key_type = Key;
    using mapped_type = Value;
    using value_type = std::conditional_t<is_set, Key, std::pair<Key, Value>>;

    static const Key& key_of(const value_type& item) {
        if constexpr (is_set) return item;
        else return item.first;
    }

private:
    struct Node {
        Node* next;// the next node in the same bucket
        // No stored hash (Redis stores none either): it is recomputed when the node moves
        // to the new array. Storing it cost 16 bytes per set member and hash field
        // (measured: 73 -> 57 B per set member), because of malloc's size classes.
        value_type item;
    };

    struct Table {
        Node** buckets = nullptr;
        std::size_t size = 0;// number of buckets: 0 or a power of two
        std::size_t used = 0;// number of keys
    };

    template<bool Const>
    class Iterator {
    public:
        using value_type = KeyTable::value_type;
        using reference = std::conditional_t<Const, const value_type&, value_type&>;
        using pointer = std::conditional_t<Const, const value_type*, value_type*>;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;

        Iterator() = default;
        // iterator -> const_iterator
        template<bool OtherConst, class = std::enable_if_t<Const && !OtherConst>>
        Iterator(const Iterator<OtherConst>& other)
            : table_(other.table_), which_(other.which_), bucket_(other.bucket_), node_(other.node_) {}

        reference operator*() const { return node_->item; }
        pointer operator->() const { return &node_->item; }

        Iterator& operator++() {
            node_ = node_->next;
            if (node_ == nullptr) advance();
            return *this;
        }
        Iterator operator++(int) {
            Iterator before = *this;
            ++*this;
            return before;
        }

        template<bool OtherConst>
        bool operator==(const Iterator<OtherConst>& other) const { return node_ == other.node_; }

    private:
        friend class KeyTable;
        template<bool> friend class Iterator;

        Iterator(const KeyTable* table, int which, std::size_t bucket, Node* node)
            : table_(table), which_(which), bucket_(bucket), node_(node) {}

        // Moves to the first node of the next non-empty bucket (in tables_[0], then in
        // tables_[1]), or to end() (node_ == nullptr).
        void advance() {
            bucket_++;
            while (which_ < 2) {
                const Table& table = table_->tables_[which_];
                for (; bucket_ < table.size; bucket_++) {
                    if (table.buckets[bucket_] != nullptr) {
                        node_ = table.buckets[bucket_];
                        return;
                    }
                }
                which_++;
                bucket_ = 0;
            }
            node_ = nullptr;
        }

        const KeyTable* table_ = nullptr;
        int which_ = 0;
        std::size_t bucket_ = 0;
        Node* node_ = nullptr;
    };

public:
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    // What extract() returns: a node taken out of the table, with its key and value,
    // that insert() can put back (RENAME changes the key in between).
    class node_type {
    public:
        node_type() = default;
        node_type(node_type&& other) noexcept : node_(std::exchange(other.node_, nullptr)) {}
        node_type& operator=(node_type&& other) noexcept {
            if (this != &other) {
                delete node_;
                node_ = std::exchange(other.node_, nullptr);
            }
            return *this;
        }
        ~node_type() { delete node_; }
        bool empty() const { return node_ == nullptr; }
        explicit operator bool() const { return node_ != nullptr; }
        Key& key() const requires(!is_set) { return node_->item.first; }
        Value& mapped() const requires(!is_set) { return node_->item.second; }

    private:
        friend class KeyTable;
        explicit node_type(Node* node) : node_(node) {}
        Node* node_ = nullptr;
    };

    struct insert_return_type {
        iterator position;
        bool inserted;
        node_type node;// the node, if it was not inserted
    };

    KeyTable() = default;
    // Sets: KeyTable<NoValue>{"a", "b"}, like std::unordered_set.
    KeyTable(std::initializer_list<Key> keys) requires(is_set) {
        for (const Key& key : keys) insert(key);
    }
    // Maps: KeyTable<V>{{"k", v}, ...}, like std::unordered_map.
    KeyTable(std::initializer_list<std::pair<Key, Value>> items) requires(!is_set) {
        for (const auto& item : items) emplace(item.first, item.second);
    }
    // A copy (COPY copies hashes and sets) has the same elements.
    KeyTable(const KeyTable& other) {
        for (const value_type& item : other) {
            prepare_insert();
            link(new Node{nullptr, item}, hash_of(key_of(item)));
        }
    }
    KeyTable& operator=(const KeyTable& other) {
        if (this != &other) *this = KeyTable(other);
        return *this;
    }
    KeyTable(KeyTable&& other) noexcept { take(other); }
    KeyTable& operator=(KeyTable&& other) noexcept {
        if (this != &other) {
            destroy();
            take(other);
        }
        return *this;
    }
    ~KeyTable() { destroy(); }

    std::size_t size() const { return tables_[0].used + tables_[1].used; }
    bool empty() const { return size() == 0; }

    iterator begin() { return first<false>(); }
    iterator end() { return iterator(); }
    const_iterator begin() const { return first<true>(); }
    const_iterator end() const { return const_iterator(); }

    iterator find(std::string_view key) { return lookup<false>(key, hash_of(key)); }
    const_iterator find(std::string_view key) const { return lookup<true>(key, hash_of(key)); }
    bool contains(std::string_view key) const { return find(key) != end(); }
    std::size_t count(std::string_view key) const { return contains(key) ? 1 : 0; }
    Value& at(std::string_view key) { return checked(find(key))->second; }
    const Value& at(std::string_view key) const { return checked(find(key))->second; }

    // Like std::unordered_map::emplace(key, value): adds the key if it is not there.
    template<class... Args>
    std::pair<iterator, bool> emplace(const Key& key, Args&&... value_arguments) requires(!is_set) {
        const std::size_t hash = hash_of(key);
        prepare_insert();
        if (iterator found = lookup<false>(key, hash); found != end()) return {found, false};
        Node* node = new Node{nullptr, value_type(std::piecewise_construct, std::forward_as_tuple(key),
                                                        std::forward_as_tuple(std::forward<Args>(value_arguments)...))};
        return {link(node, hash), true};
    }

    // Like std::unordered_map::insert_or_assign(): sets the key's value, adding the key if needed.
    template<class V>
    std::pair<iterator, bool> insert_or_assign(const Key& key, V&& value) requires(!is_set) {
        auto result = emplace(key, std::forward<V>(value));
        if (!result.second) result.first->second = std::forward<V>(value);
        return result;
    }

    // The value of `key`, added with Value() first if the key is not there.
    Value& operator[](const Key& key) requires(!is_set) { return emplace(key).first->second; }

    // Sets: adds the key if it is not there (like std::unordered_set::insert()).
    std::pair<iterator, bool> insert(Key key) requires(is_set) {
        const std::size_t hash = hash_of(key);
        prepare_insert();
        if (iterator found = lookup<false>(key, hash); found != end()) return {found, false};
        return {link(new Node{nullptr, std::move(key)}, hash), true};
    }
    template<class... Args>
    std::pair<iterator, bool> emplace(Args&&... arguments) requires(is_set) {
        return insert(Key(std::forward<Args>(arguments)...));
    }
    template<class It>
    void insert(It first, It last) requires(is_set) {
        for (; first != last; ++first) insert(Key(*first));
    }

    /*
    A random element, for SPOP, SRANDMEMBER, HRANDFIELD and ZRANDMEMBER, picked as
    before with std::unordered_map (and like Redis's dictGetFairRandomKey(), roughly):
    a random non-empty bucket, then a random element in it. After many deletions most
    buckets are empty, so after 100 empty ones it walks to a random position instead.
    Call only when the table is not empty.
    */
    template<class Random>
    const value_type& random_element(Random& random) const {
        const std::size_t total = tables_[0].size + tables_[1].size;
        for (int attempt = 0; attempt < 100; attempt++) {
            std::size_t bucket = random() % total;
            const Table& table = bucket < tables_[0].size ? tables_[0] : tables_[1];
            if (bucket >= tables_[0].size) bucket -= tables_[0].size;
            std::size_t length = 0;
            for (const Node* node = table.buckets[bucket]; node != nullptr; node = node->next) length++;
            if (length == 0) continue;
            const Node* node = table.buckets[bucket];
            for (std::size_t skip = random() % length; skip > 0; skip--) node = node->next;
            return node->item;
        }
        auto position = begin();
        for (std::size_t skip = random() % size(); skip > 0; skip--) ++position;
        return *position;
    }

    // Same elements (and the same values).
    bool operator==(const KeyTable& other) const {
        if (size() != other.size()) return false;
        for (const value_type& item : *this) {
            auto found = other.find(key_of(item));
            if (found == other.end()) return false;
            if constexpr (!is_set) {
                if (!(found->second == item.second)) return false;
            }
        }
        return true;
    }

    // Removes the element; other iterators stay valid. Returns the iterator after it.
    iterator erase(const_iterator position) {
        int which = 0;
        std::size_t bucket = 0;
        locate(position.node_, which, bucket);
        iterator next(this, which, bucket, position.node_);
        ++next;
        delete unlink(position);
        return next;
    }

    std::size_t erase(std::string_view key) {
        const_iterator found = find(key);
        if (found == end()) return 0;
        erase(found);
        prepare_erase();
        return 1;
    }

    node_type extract(const_iterator position) { return node_type(unlink(position)); }

    insert_return_type insert(node_type&& handle) {
        if (handle.empty()) return {end(), false, node_type()};
        Node* node = handle.node_;
        const std::size_t hash = hash_of(key_of(node->item));// the key may have been changed
        prepare_insert();
        if (iterator found = lookup<false>(key_of(node->item), hash); found != end()) {
            return {found, false, std::move(handle)};
        }
        handle.node_ = nullptr;
        return {link(node, hash), true, node_type()};
    }

    void clear() {
        destroy();
        tables_[0] = Table{};
        tables_[1] = Table{};
        rehash_index_ = not_rehashing;
    }

    bool rehashing() const { return rehash_index_ != not_rehashing; }
    std::size_t bucket_total() const { return tables_[0].size + tables_[1].size; }// for tests

    void swap(KeyTable& other) noexcept {
        std::swap(tables_, other.tables_);
        std::swap(rehash_index_, other.rehash_index_);
    }

private:
    static constexpr std::size_t not_rehashing = static_cast<std::size_t>(-1);
    static constexpr std::size_t initial_size = 4;
    static constexpr std::size_t buckets_per_step = 2;// old buckets moved by each insert

    static std::size_t hash_of(std::string_view key) { return std::hash<std::string_view>{}(key); }

    template<class It>
    It checked(It found) const {
        if (found == It()) throw std::out_of_range("KeyTable::at: no such key");
        return found;
    }

    static Node** allocate_buckets(std::size_t count) {
        // calloc: big arrays get fresh zero pages from the kernel, nothing is zero-filled here
        void* memory = std::calloc(count, sizeof(Node*));
        if (memory == nullptr) throw std::bad_alloc();
        return static_cast<Node**>(memory);
    }

    template<bool Const>
    Iterator<Const> first() const {
        for (int which = 0; which < 2; which++) {
            const Table& table = tables_[which];
            for (std::size_t bucket = 0; bucket < table.size; bucket++) {
                if (table.buckets[bucket] != nullptr) return Iterator<Const>(this, which, bucket, table.buckets[bucket]);
            }
        }
        return Iterator<Const>();
    }

    template<bool Const>
    Iterator<Const> lookup(std::string_view key, std::size_t hash) const {
        for (int which = 0; which < 2; which++) {
            const Table& table = tables_[which];
            if (table.size == 0) continue;
            const std::size_t bucket = hash & (table.size - 1);
            // old buckets before rehash_index_ were moved already: they are empty
            for (Node* node = table.buckets[bucket]; node != nullptr; node = node->next) {
                if (key_of(node->item) == key) return Iterator<Const>(this, which, bucket, node);
            }
            if (!rehashing()) break;
        }
        return Iterator<Const>();
    }

    // Before an insert: start growing if the table is full, and move a few old buckets
    // if it is growing.
    void prepare_insert() {
        if (rehashing()) {
            rehash_step(buckets_per_step);
            return;
        }
        if (tables_[0].size == 0) {
            tables_[0].buckets = allocate_buckets(initial_size);
            tables_[0].size = initial_size;
            return;
        }
        if (tables_[0].used >= tables_[0].size) {// load factor 1, as in Redis
            std::size_t new_size = tables_[0].size;
            while (new_size < tables_[0].used * 2) new_size *= 2;
            start_rehash(new_size);
        }
    }

    // After an erase(key): start shrinking if under 1 in 8 buckets is used, and move a
    // few old buckets if the table is growing or shrinking.
    void prepare_erase() {
        if (rehashing()) {
            rehash_step(buckets_per_step);
            return;
        }
        if (tables_[0].size > initial_size && tables_[0].used * 8 < tables_[0].size) {
            std::size_t new_size = initial_size;
            while (new_size < tables_[0].used * 2) new_size *= 2;// half full afterwards
            start_rehash(new_size);
        }
    }

    // Allocates the new array (bigger or smaller) and moves the first few buckets.
    void start_rehash(std::size_t new_size) {
        tables_[1].buckets = allocate_buckets(new_size);
        tables_[1].size = new_size;
        tables_[1].used = 0;
        rehash_index_ = 0;
        rehash_step(buckets_per_step);
    }

    // Moves the keys of `steps` non-empty old buckets to the new array, visiting at most
    // 10 empty buckets per step (as Redis's dictRehash() does), so one call stays short.
    void rehash_step(std::size_t steps) {
        std::size_t empty_visits = steps * 10;
        Table& old_table = tables_[0];
        Table& new_table = tables_[1];
        while (steps > 0 && old_table.used > 0) {
            while (old_table.buckets[rehash_index_] == nullptr) {
                rehash_index_++;
                if (--empty_visits == 0) return;
            }
            Node* node = old_table.buckets[rehash_index_];
            while (node != nullptr) {
                Node* next = node->next;
                const std::size_t bucket = hash_of(key_of(node->item)) & (new_table.size - 1);
                node->next = new_table.buckets[bucket];
                new_table.buckets[bucket] = node;
                old_table.used--;
                new_table.used++;
                node = next;
            }
            old_table.buckets[rehash_index_] = nullptr;
            rehash_index_++;
            steps--;
        }
        if (old_table.used == 0) {// done: the new array becomes the only one
            std::free(old_table.buckets);
            tables_[0] = new_table;
            tables_[1] = Table{};
            rehash_index_ = not_rehashing;
        }
    }

    // Puts a node into the array new keys go to. `hash` is hash_of() its key.
    iterator link(Node* node, std::size_t hash) {
        const int which = rehashing() ? 1 : 0;
        Table& table = tables_[which];
        const std::size_t bucket = hash & (table.size - 1);
        node->next = table.buckets[bucket];
        table.buckets[bucket] = node;
        table.used++;
        return iterator(this, which, bucket, node);
    }

    // Where a node is now. Found from its hash, not from the iterator, which may be
    // older than an insert that moved the node to the new array.
    void locate(const Node* node, int& which, std::size_t& bucket) const {
        for (which = 0; which < 2; which++) {
            const Table& table = tables_[which];
            if (table.size == 0) continue;
            bucket = hash_of(key_of(node->item)) & (table.size - 1);
            for (const Node* in_bucket = table.buckets[bucket]; in_bucket != nullptr; in_bucket = in_bucket->next) {
                if (in_bucket == node) return;
            }
        }
        std::abort();// not in the table: a bug in the caller
    }

    // Takes the node out of its bucket and returns it (not freed).
    Node* unlink(const_iterator position) {
        int which = 0;
        std::size_t bucket = 0;
        locate(position.node_, which, bucket);
        Table& table = tables_[which];
        Node** link = &table.buckets[bucket];
        while (*link != position.node_) link = &(*link)->next;
        *link = position.node_->next;
        table.used--;
        position.node_->next = nullptr;
        return position.node_;
    }

    void destroy() {
        for (Table& table : tables_) {
            for (std::size_t bucket = 0; bucket < table.size; bucket++) {
                for (Node* node = table.buckets[bucket]; node != nullptr;) {
                    Node* next = node->next;
                    delete node;
                    node = next;
                }
            }
            std::free(table.buckets);
            table.buckets = nullptr;
        }
    }

    void take(KeyTable& other) {
        tables_[0] = std::exchange(other.tables_[0], Table{});
        tables_[1] = std::exchange(other.tables_[1], Table{});
        rehash_index_ = std::exchange(other.rehash_index_, not_rehashing);
    }

    Table tables_[2];
    std::size_t rehash_index_ = not_rehashing;// the next old bucket to move, while growing
};

}  // namespace storage
