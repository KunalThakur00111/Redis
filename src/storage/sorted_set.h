#pragma once

#include <algorithm>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstddef>
#include <new>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "grisu.h"
#include "key_table.h"

namespace storage {

/*
A Redis sorted set: unique members, each with a score (a double), kept in order of
score, and members with the same score in byte order of the member.

The same design as Redis's t_zset.c, written again in C++:

  - a skiplist keeps the members in order. It is a linked list where each node also has
    "express lanes": level 0 links every node, level 1 skips about 4 nodes, level 2
    about 16, and so on (a new node gets level k with probability 1/4^(k-1)). A search
    starts on the highest lane of the header and drops a lane each time the next jump
    would go too far, so it visits O(log n) nodes.
  - every link also stores its span: how many nodes it jumps over. Adding up the spans
    while searching gives a member's rank (its position) in O(log n), and walking down
    by spans finds the member at a rank in O(log n). That is what makes ZRANK and
    ZRANGE fast even in the middle of a huge set.
  - a hash table maps each member to its node, so ZSCORE and "is it there?" are O(1).
    Its keys are string_views into the node's own member string, so a member is stored
    once.

        header                                 levels: 3   length: 4
        [L2]-----------------------------> [c 3] ------------------> NULL   span 3, then 2
        [L1]--------------> [b 2] -------> [c 3] -------> [d 4] ---> NULL
        [L0]---> [a 1] ---> [b 2] -------> [c 3] -------> [d 4] ---> NULL
                    <-backward--   <-backward--   <-backward--

Redis also has a compact encoding (listpack) for small sets. It behaves the same with
one exception this class copies, because almost every real sorted set is small: a
score of -0 is stored as 0.
*/
class SortedSet {
public:
    struct Node;
    struct Level {
        Node* forward = nullptr;// next node on this lane
        std::size_t span = 0;// how many level-0 steps that link covers
    };
    struct Node {
        std::string member;
        double score;
        Node* backward;// previous node on level 0 (nullptr for the first node)
        int level_count;// how many Levels follow this struct in memory

        // The levels are stored right after the Node, in the same allocation.
        Level* levels() { return std::launder(reinterpret_cast<Level*>(this + 1)); }
        const Level* levels() const { return std::launder(reinterpret_cast<const Level*>(this + 1)); }
        const Node* next() const { return levels()[0].forward; }
        const Node* previous() const { return backward; }
    };

    // min..max of scores; "(" in a command makes a side exclusive.
    struct ScoreRange {
        double min = 0;
        double max = 0;
        bool min_exclusive = false;
        bool max_exclusive = false;
    };
    // One side of a ZRANGEBYLEX range: "-" (before everything), "+" (after
    // everything), or "[value" / "(value".
    struct LexBound {
        enum class Kind { minimum, maximum, value } kind = Kind::value;
        std::string value;
        bool exclusive = false;
    };
    struct LexRange {
        LexBound min;
        LexBound max;
    };

    SortedSet() : header_(create_node(max_level, 0, std::string())) {}
    ~SortedSet() { destroy(); }

    SortedSet(const SortedSet& other) : SortedSet() {
        for (const Node* node = other.first(); node; node = node->next()) insert(node->member, node->score);
    }
    SortedSet& operator=(const SortedSet& other) {
        if (this != &other) {
            SortedSet copy(other);
            swap(copy);
        }
        return *this;
    }
    SortedSet(SortedSet&& other) noexcept : SortedSet() { swap(other); }
    SortedSet& operator=(SortedSet&& other) noexcept {
        swap(other);
        return *this;
    }
    void swap(SortedSet& other) noexcept {
        std::swap(header_, other.header_);
        std::swap(tail_, other.tail_);
        std::swap(length_, other.length_);
        std::swap(level_, other.level_);
        index_.swap(other.index_);
    }

    std::size_t size() const { return length_; }
    bool empty() const { return length_ == 0; }
    const Node* first() const { return header_->levels()[0].forward; }
    const Node* last() const { return tail_; }
    // member -> node, for O(1) lookups and for picking random members
    using Index = KeyTable<Node*, std::string_view>;// grows step by step, see key_table.h
    const Index& index() const { return index_; }

    const Node* find(std::string_view member) const {
        auto found = index_.find(member);
        return found == index_.end() ? nullptr : found->second;
    }

    // Adds a member that is not in the set yet (the caller checks with find()).
    void insert(std::string member, double score) {
        Node* node = create_node(random_level(), normalize(score), std::move(member));
        link(node);
        index_.emplace(std::string_view(node->member), node);
    }

    // Changes the score of a member that is in the set. Like Redis's zslUpdateScore(): if
    // the node stays in the same place only the score changes, otherwise the same node is
    // unlinked and linked again at its new place (so index_ keeps pointing to it).
    void set_score(const Node* member_node, double score) {
        score = normalize(score);
        Node* node = const_cast<Node*>(member_node);
        if ((node->backward == nullptr || node->backward->score < score) &&
            (node->levels()[0].forward == nullptr || node->levels()[0].forward->score > score)) {
            node->score = score;
            return;
        }
        Node* update[max_level];
        find_update(node->score, node->member, update);
        unlink(node, update);
        node->score = score;
        link(node);
    }

    bool erase(std::string_view member) {
        auto found = index_.find(member);
        if (found == index_.end()) return false;
        Node* node = found->second;
        Node* update[max_level];
        find_update(node->score, node->member, update);
        index_.erase(found);
        unlink(node, update);
        destroy_node(node);
        return true;
    }

    // 1-based position of a member of the set (Redis's zslGetRank()).
    std::size_t rank(const Node* target) const {
        std::size_t rank = 0;
        const Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            while (x->levels()[i].forward && !before(target->score, target->member, x->levels()[i].forward)) {
                rank += x->levels()[i].span;
                x = x->levels()[i].forward;
            }
            if (x == target) return rank;
        }
        return 0;
    }

    // The member at a 1-based rank, or nullptr (Redis's zslGetElementByRank()).
    const Node* at_rank(std::size_t rank) const {
        std::size_t traversed = 0;
        const Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            while (x->levels()[i].forward && traversed + x->levels()[i].span <= rank) {
                traversed += x->levels()[i].span;
                x = x->levels()[i].forward;
            }
            if (traversed == rank) return x == header_ ? nullptr : x;
        }
        return nullptr;
    }

    static bool above_min(double score, const ScoreRange& range) {
        return range.min_exclusive ? score > range.min : score >= range.min;
    }
    static bool below_max(double score, const ScoreRange& range) {
        return range.max_exclusive ? score < range.max : score <= range.max;
    }
    static bool above_min(std::string_view member, const LexRange& range) {
        const int order = compare(member, range.min);
        return range.min.exclusive ? order > 0 : order >= 0;
    }
    static bool below_max(std::string_view member, const LexRange& range) {
        const int order = compare(member, range.max);
        return range.max.exclusive ? order < 0 : order <= 0;
    }

    /*
    The n-th member inside the range, counting from 0 at the lowest one; a negative n
    counts from the highest one (-1). nullptr if there is no such member. Same result as
    Redis's zslNthInRange() / zslNthInLexRange(), found through ranks: the rank of the
    first (or last) member in range, plus n.
    */
    template<class Range>
    const Node* nth_in_range(const Range& range, long long n) const {
        if (n >= 0) {
            std::size_t before_range = 0;// how many members are below the range
            const Node* x = header_;
            for (int i = level_ - 1; i >= 0; i--) {
                while (x->levels()[i].forward && !above_min(key_of(x->levels()[i].forward, range), range)) {
                    before_range += x->levels()[i].span;
                    x = x->levels()[i].forward;
                }
            }
            if (static_cast<unsigned long long>(n) >= length_ - before_range) return nullptr;
            const Node* node = at_rank(before_range + 1 + static_cast<std::size_t>(n));
            return node && below_max(key_of(node, range), range) ? node : nullptr;
        }
        std::size_t up_to_range_end = 0;// rank of the last member <= max
        const Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            while (x->levels()[i].forward && below_max(key_of(x->levels()[i].forward, range), range)) {
                up_to_range_end += x->levels()[i].span;
                x = x->levels()[i].forward;
            }
        }
        const unsigned long long back = static_cast<unsigned long long>(-(n + 1));// n = -1 -> 0 steps back
        if (back >= up_to_range_end) return nullptr;
        const Node* node = at_rank(up_to_range_end - static_cast<std::size_t>(back));
        return node && above_min(key_of(node, range), range) ? node : nullptr;
    }

    // Removes the members inside a score or lex range; returns how many.
    template<class Range>
    std::size_t erase_range(const Range& range) {
        Node* update[max_level];
        Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            while (x->levels()[i].forward && !above_min(key_of(x->levels()[i].forward, range), range)) {
                x = x->levels()[i].forward;
            }
            update[i] = x;
        }
        x = x->levels()[0].forward;
        std::size_t removed = 0;
        while (x && below_max(key_of(x, range), range)) {
            Node* next = x->levels()[0].forward;
            index_.erase(std::string_view(x->member));
            unlink(x, update);
            destroy_node(x);
            removed++;
            x = next;
        }
        return removed;
    }

    // Removes the members with 1-based ranks start..end (both included).
    std::size_t erase_ranks(std::size_t start, std::size_t end) {
        Node* update[max_level];
        std::size_t traversed = 0;
        Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            while (x->levels()[i].forward && traversed + x->levels()[i].span < start) {
                traversed += x->levels()[i].span;
                x = x->levels()[i].forward;
            }
            update[i] = x;
        }
        traversed++;
        x = x->levels()[0].forward;
        std::size_t removed = 0;
        while (x && traversed <= end) {
            Node* next = x->levels()[0].forward;
            index_.erase(std::string_view(x->member));
            unlink(x, update);
            destroy_node(x);
            removed++;
            traversed++;
            x = next;
        }
        return removed;
    }

    // The order of the set: by score, then by member bytes (like memcmp, as Redis's sdscmp()).
    static bool less(double score_a, std::string_view member_a, double score_b, std::string_view member_b) {
        return score_a < score_b || (score_a == score_b && member_a < member_b);
    }

private:
    static constexpr int max_level = 32;// Redis's ZSKIPLIST_MAXLEVEL: enough for 2^64 members

    Node* header_;// a node with no member whose levels start every lane
    Node* tail_ = nullptr;
    std::size_t length_ = 0;
    int level_ = 1;// the highest lane in use
    Index index_;

    // -0 == 0 for every comparison, so this only changes how the score prints.
    static double normalize(double score) { return score == 0 ? 0.0 : score; }

    // Redis's zslRandomLevel(): one more level with probability 1/4, at most 32.
    static int random_level() {
        thread_local std::mt19937 engine{std::random_device{}()};
        int level = 1;
        while (level < max_level && (engine() & 0xFFFF) < (0xFFFF / 4)) level++;
        return level;
    }

    static Node* create_node(int levels, double score, std::string member) {
        void* memory = ::operator new(sizeof(Node) + static_cast<std::size_t>(levels) * sizeof(Level));
        Node* node = new (memory) Node{std::move(member), score, nullptr, levels};
        for (int i = 0; i < levels; i++) new (reinterpret_cast<Level*>(node + 1) + i) Level{};
        return node;
    }
    static void destroy_node(Node* node) {
        node->~Node();
        ::operator delete(node);
    }
    void destroy() {
        if (header_ == nullptr) return;
        Node* node = header_->levels()[0].forward;
        while (node) {
            Node* next = node->levels()[0].forward;
            destroy_node(node);
            node = next;
        }
        destroy_node(header_);
        header_ = nullptr;
    }

    // Does (score, member) come before node? (The header has no member and is never asked.)
    static bool before(double score, std::string_view member, const Node* node) {
        return less(score, member, node->score, node->member);
    }

    static double key_of(const Node* node, const ScoreRange&) { return node->score; }
    static std::string_view key_of(const Node* node, const LexRange&) { return node->member; }

    // Redis's sdscmplex(): the special bounds "-" and "+" sort before / after everything.
    static int compare(std::string_view member, const LexBound& bound) {
        if (bound.kind == LexBound::Kind::minimum) return 1;
        if (bound.kind == LexBound::Kind::maximum) return -1;
        const int order = member.compare(bound.value);
        return order < 0 ? -1 : order > 0 ? 1 : 0;
    }

    // For each lane, the last node before (score, member): the nodes whose links change.
    void find_update(double score, std::string_view member, Node** update) const {
        Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            while (x->levels()[i].forward && less(x->levels()[i].forward->score, x->levels()[i].forward->member,
                                                  score, member)) {
                x = x->levels()[i].forward;
            }
            update[i] = x;
        }
    }

    // Redis's zslInsert(), for a node that is already allocated.
    void link(Node* node) {
        Node* update[max_level];
        std::size_t rank[max_level];
        Node* x = header_;
        for (int i = level_ - 1; i >= 0; i--) {
            rank[i] = i == level_ - 1 ? 0 : rank[i + 1];// how many nodes were passed to get here
            while (x->levels()[i].forward && less(x->levels()[i].forward->score, x->levels()[i].forward->member,
                                                  node->score, node->member)) {
                rank[i] += x->levels()[i].span;
                x = x->levels()[i].forward;
            }
            update[i] = x;
        }
        const int level = node->level_count;
        if (level > level_) {// new lanes start at the header and span the whole list
            for (int i = level_; i < level; i++) {
                rank[i] = 0;
                update[i] = header_;
                update[i]->levels()[i].span = length_;
            }
            level_ = level;
        }
        for (int i = 0; i < level; i++) {
            node->levels()[i].forward = update[i]->levels()[i].forward;
            update[i]->levels()[i].forward = node;
            node->levels()[i].span = update[i]->levels()[i].span - (rank[0] - rank[i]);
            update[i]->levels()[i].span = (rank[0] - rank[i]) + 1;
        }
        for (int i = level; i < level_; i++) update[i]->levels()[i].span++;// links that now jump over it

        node->backward = update[0] == header_ ? nullptr : update[0];
        if (node->levels()[0].forward) node->levels()[0].forward->backward = node;
        else tail_ = node;
        length_++;
    }

    // Redis's zslDeleteNode(): takes the node out of every lane, without freeing it.
    void unlink(Node* node, Node** update) {
        for (int i = 0; i < level_; i++) {
            if (update[i]->levels()[i].forward == node) {
                update[i]->levels()[i].span += node->levels()[i].span - 1;
                update[i]->levels()[i].forward = node->levels()[i].forward;
            } else {
                update[i]->levels()[i].span -= 1;
            }
        }
        if (node->levels()[0].forward) node->levels()[0].forward->backward = node->backward;
        else tail_ = node->backward;
        while (level_ > 1 && header_->levels()[level_ - 1].forward == nullptr) level_--;
        length_--;
        // node may be linked again (set_score), so clear its links
        for (int i = 0; i < node->level_count; i++) node->levels()[i] = Level{};
        node->backward = nullptr;
    }
};

/*
A score as Redis prints it (its d2string()): "inf", "-inf", "-0"; whole numbers up to
2^62 as integers; anything else with digits that read back as exactly the
same double (Grisu2, like Redis: nearly always the fewest digits), as plain decimals
when short ("0.001", "1500.5") and in e-notation otherwise ("1e-7", "1.5e+21"), the
same layout as Redis's fpconv_dtoa().
*/
inline std::string format_score(double value) {
    if (std::isnan(value)) return "nan";
    if (std::isinf(value)) return value < 0 ? "-inf" : "inf";
    if (value == 0) return std::signbit(value) ? "-0" : "0";
    constexpr double whole_limit = static_cast<double>(LLONG_MAX / 2);
    if (value >= -whole_limit && value <= whole_limit) {
        const long long whole = static_cast<long long>(value);
        if (static_cast<double>(whole) == value) return std::to_string(whole);
    }

    // Grisu2's digits, the same as Redis's (see grisu.h): value = digits * 10^k.
    const bool negative = value < 0;
    int k = 0;
    const std::string digits = grisu::digits(value, k);

    // The rest is fpconv's emit_digits().
    const int count = static_cast<int>(digits.size());
    const int magnitude = std::abs(k + count - 1);
    std::string out = negative ? "-" : "";
    if (k >= 0 && magnitude < count + 7) {// a plain whole number
        out += digits;
        out.append(static_cast<std::size_t>(k), '0');
        return out;
    }
    if (k < 0 && (k > -7 || magnitude < 4)) {// a plain decimal
        const int offset = count - std::abs(k);
        if (offset <= 0) {
            out += "0.";
            out.append(static_cast<std::size_t>(-offset), '0');
            out += digits;
        } else {
            out += digits.substr(0, static_cast<std::size_t>(offset));
            out += '.';
            out += digits.substr(static_cast<std::size_t>(offset));
        }
        return out;
    }
    out += digits[0];// e-notation
    if (count > 1) {
        out += '.';
        out += digits.substr(1);
    }
    out += 'e';
    out += (k + count - 1 < 0) ? '-' : '+';
    out += std::to_string(magnitude);
    return out;
}

}  // namespace storage
