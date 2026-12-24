// Checks storage::KeyTable (the table that grows step by step) against
// std::unordered_map: random inserts, lookups, erases (by key and by iterator, also
// with iterators kept across inserts), extract + insert with a new key (RENAME),
// operator[], iteration, moves and clear, comparing everything after each step and
// in the middle of growing. Then the set mode (KeyTable<NoValue>) against
// std::unordered_set, with copies, == and random_element().

#include "../src/storage/key_table.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

int failures = 0;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
            if (++failures > 10) std::exit(1); \
        } \
    } while (0)

using Table = storage::KeyTable<std::string>;
using Model = std::unordered_map<std::string, std::string>;

// Every element of the table once, and the same as the model.
void compare(const Table& table, const Model& model) {
    CHECK(table.size() == model.size());
    CHECK(table.empty() == model.empty());
    std::size_t seen = 0;
    for (const auto& [key, value] : table) {
        auto found = model.find(key);
        CHECK(found != model.end() && found->second == value);
        seen++;
    }
    CHECK(seen == model.size());
    for (const auto& [key, value] : model) {
        auto found = table.find(key);
        CHECK(found != table.end() && found->second == value);
    }
}

}  // namespace

int main() {
    std::mt19937_64 random(12345);
    for (int round = 0; round < 6; round++) {
        Table table;
        Model model;
        const std::size_t key_range = round < 3 ? 300 : 200000;// small: many collisions of one key
        const int steps = round < 3 ? 20000 : 400000;
        auto any_key = [&] { return "key:" + std::to_string(random() % key_range); };
        int growing_seen = 0;
        for (int step = 0; step < steps; step++) {
            const int what = static_cast<int>(random() % 100);
            const std::string key = any_key();
            if (what < 45) {// emplace
                const std::string value = "v" + std::to_string(step);
                auto [position, inserted] = table.emplace(key, value);
                auto [model_position, model_inserted] = model.emplace(key, value);
                CHECK(inserted == model_inserted);
                CHECK(position->first == key && position->second == model_position->second);
            } else if (what < 60) {// find
                auto found = table.find(key);
                auto model_found = model.find(key);
                CHECK((found == table.end()) == (model_found == model.end()));
                if (found != table.end()) CHECK(found->second == model_found->second);
                CHECK(table.count(key) == model.count(key));
            } else if (what < 70) {// erase by key
                CHECK(table.erase(key) == model.erase(key));
            } else if (what < 78) {// erase an iterator kept across a few inserts
                auto kept = table.find(key);
                for (int i = 0; i < 3; i++) {
                    const std::string other = any_key();
                    table.emplace(other, "x");
                    model.emplace(other, "x");
                }
                if (kept != table.end()) {
                    CHECK(kept->first == key);// dereferencing a kept iterator is fine
                    table.erase(kept);
                    model.erase(key);
                }
            } else if (what < 85) {// RENAME: extract, change the key, insert
                auto found = table.find(key);
                const std::string to = any_key();
                if (found != table.end() && to != key) {
                    table.erase(to);
                    model.erase(to);
                    auto node = table.extract(found);
                    CHECK(node && node.key() == key);
                    node.key() = to;
                    auto result = table.insert(std::move(node));
                    CHECK(result.inserted && result.position->first == to);
                    auto model_node = model.extract(key);
                    model_node.key() = to;
                    model.insert(std::move(model_node));
                }
            } else if (what < 92) {// operator[]
                table[key] += "+";
                model[key] += "+";
            } else if (what < 96) {// erase while iterating: every element whose value ends in '5'
                if (random() % 20 == 0) {
                    for (auto it = table.begin(); it != table.end();) {
                        if (it->second.back() == '5') {
                            model.erase(it->first);
                            it = table.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
            } else if (what < 99) {// a move keeps everything
                if (random() % 50 == 0) {
                    Table moved(std::move(table));
                    CHECK(table.empty());
                    table = std::move(moved);
                }
            } else if (random() % 200 == 0) {
                table.clear();
                model.clear();
            }
            if (table.rehashing()) growing_seen++;
            if (step % (round < 3 ? 997 : 49999) == 0 || (table.rehashing() && random() % 5000 == 0)) {
                compare(table, model);
            }
        }
        compare(table, model);
        CHECK(growing_seen > 0);// the steps above did run while it was growing
    }

    // Sets, copies, == and random_element().
    {
        using Set = storage::KeyTable<storage::NoValue>;
        Set set{"a", "b"};
        std::unordered_set<std::string> model{"a", "b"};
        for (int step = 0; step < 300000; step++) {
            const std::string member = "m" + std::to_string(random() % 50000);
            const int what = static_cast<int>(random() % 10);
            if (what < 6) {
                CHECK(set.insert(member).second == model.insert(member).second);
            } else if (what < 9) {
                CHECK(set.erase(member) == model.erase(member));
            } else if (random() % 2000 == 0) {
                Set copy(set);// copied in the middle of growing, too
                CHECK(copy == set && copy.size() == model.size());
                copy.insert("only-in-copy");
                CHECK(!(copy == set) && set.count("only-in-copy") == 0);
            }
            if (!set.empty() && random() % 100 == 0) CHECK(model.count(set.random_element(random)) == 1);
        }
        CHECK(set.size() == model.size());
        for (const std::string& member : model) CHECK(set.count(member) == 1);
        std::size_t seen = 0;
        for (const std::string& member : set) seen += model.count(member);
        CHECK(seen == model.size());

        // emptied by erase(key) (like SPOP), the table shrinks, so random picks stay quick
        {
            Set drained;
            for (int i = 0; i < 100000; i++) drained.insert("d" + std::to_string(i));
            for (int i = 0; i < 99990; i++) CHECK(drained.erase("d" + std::to_string(i)) == 1);
            CHECK(drained.size() == 10);
            for (int i = 0; i < 1000; i++) {
                const std::string& member = drained.random_element(random);
                CHECK(member.size() == 6 && member.compare(0, 2, "d9") == 0);// d99990..d99999
            }
            CHECK(drained.bucket_total() <= 256);// 160 measured; 131072 before it shrank
        }

        // every element can be picked: 20 members, 4000 picks
        Set small;
        for (int i = 0; i < 20; i++) small.insert("s" + std::to_string(i));
        std::unordered_map<std::string, int> picked;
        for (int i = 0; i < 4000; i++) picked[small.random_element(random)]++;
        CHECK(picked.size() == 20);
        for (const auto& [member, times] : picked) CHECK(times > 50);// about 200 each

        // string_view keys (the sorted-set index): the keys point into strings kept elsewhere
        std::vector<std::string> members;
        for (int i = 0; i < 10000; i++) members.push_back("member-" + std::to_string(i));
        storage::KeyTable<int, std::string_view> index;
        for (int i = 0; i < 10000; i++) CHECK(index.emplace(std::string_view(members[i]), i).second);
        for (int i = 0; i < 10000; i++) CHECK(index.at(std::string("member-") + std::to_string(i)) == i);
        CHECK(index.find("member-10000") == index.end());
    }

    if (failures) {
        std::fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    std::printf("KeyTable tests passed\n");
    return 0;
}
