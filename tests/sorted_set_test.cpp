// Checks storage::SortedSet (the skiplist + hash table) against a simple model: a
// std::set of (score, member) pairs, which is obviously right but slow. Random
// operations on sets of up to a few thousand members, comparing every answer, including
// ranks and ranges in the middle of big sets where the skiplist's spans matter.

#include "../src/storage/sorted_set.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using storage::SortedSet;
using Model = std::set<std::pair<double, std::string>>;

int failures = 0;

void check(bool condition, const char* what, long step) {
    if (!condition && failures++ < 10) std::fprintf(stderr, "step %ld: %s\n", step, what);
}

// Walks the whole skiplist both ways and compares it with the model.
void compare_all(const SortedSet& zset, const Model& model, long step) {
    check(zset.size() == model.size(), "size", step);
    auto it = model.begin();
    std::size_t rank = 1;
    for (const auto* node = zset.first(); node; node = node->next(), ++it, ++rank) {
        if (it == model.end()) { check(false, "longer than the model", step); return; }
        check(node->score == it->first && node->member == it->second, "order", step);
        check(zset.rank(node) == rank, "rank()", step);
        check(zset.at_rank(rank) == node, "at_rank()", step);
        check(zset.find(node->member) == node, "find()", step);
    }
    check(it == model.end(), "shorter than the model", step);
    auto back = model.rbegin();
    for (const auto* node = zset.last(); node; node = node->previous(), ++back) {
        if (back == model.rend()) { check(false, "backward walk too long", step); return; }
        check(node->member == back->second, "backward order", step);
    }
}

// The members of the model inside a range, in order.
std::vector<std::string> model_range(const Model& model, const SortedSet::ScoreRange& range) {
    std::vector<std::string> members;
    for (const auto& [score, member] : model) {
        if (SortedSet::above_min(score, range) && SortedSet::below_max(score, range)) members.push_back(member);
    }
    return members;
}
std::vector<std::string> model_range(const Model& model, const SortedSet::LexRange& range) {
    std::vector<std::string> members;
    for (const auto& [score, member] : model) {
        if (SortedSet::above_min(member, range) && SortedSet::below_max(member, range)) members.push_back(member);
    }
    return members;
}

}  // namespace

int main() {
    std::mt19937_64 random(12345);
    auto pick = [&](std::uint64_t n) { return random() % n; };
    for (int round = 0; round < 6; round++) {
        SortedSet zset;
        Model model;
        std::map<std::string, double> scores;// member -> score, for the model
        const std::uint64_t members = round < 3 ? 50 : 5000;
        // Lex ranges only make sense when all scores are equal (as Redis documents).
        const bool same_score = round % 3 == 2;
        auto random_score = [&]() -> double {
            if (same_score) return 0;
            switch (pick(4)) {
            case 0: return static_cast<double>(pick(20)) - 10;// many ties
            case 1: return std::ldexp(static_cast<double>(pick(1000)), -3);
            case 2: return pick(50) == 0 ? (pick(2) ? INFINITY : -INFINITY) : -0.0;
            default: return static_cast<double>(random() % 1000000) / 7;
            }
        };
        auto random_member = [&]() { return "m" + std::to_string(pick(members)); };

        for (long step = 0; step < 60000; step++) {
            const std::string member = random_member();
            const auto known = scores.find(member);
            switch (pick(10)) {
            case 0: case 1: case 2: {// add or change a score
                const double score = random_score();
                const double stored = score == 0 ? 0.0 : score;
                if (known == scores.end()) {
                    zset.insert(member, score);
                } else {
                    zset.set_score(zset.find(member), score);
                    model.erase({known->second, member});
                }
                model.insert({stored, member});
                scores[member] = stored;
                break;
            }
            case 3: {// remove
                const bool removed = zset.erase(member);
                check(removed == (known != scores.end()), "erase()", step);
                if (known != scores.end()) {
                    model.erase({known->second, member});
                    scores.erase(known);
                }
                break;
            }
            case 4: case 5: {// rank of a member, member at a rank
                if (!model.empty()) {
                    const std::size_t rank = static_cast<std::size_t>(pick(model.size())) + 1;
                    const auto* node = zset.at_rank(rank);
                    const auto& expected = *std::next(model.begin(), static_cast<std::ptrdiff_t>(rank - 1));
                    check(node && node->member == expected.second, "at_rank() in the middle", step);
                    check(node && zset.rank(node) == rank, "rank() in the middle", step);
                }
                check(zset.at_rank(model.size() + 1) == nullptr, "at_rank() past the end", step);
                break;
            }
            case 6: case 7: {// the n-th member of a range, both directions
                std::vector<std::string> expected;
                long long n = static_cast<long long>(pick(40)) - 20;
                const SortedSet::Node* node = nullptr;
                if (same_score) {
                    SortedSet::LexRange range;
                    using Kind = SortedSet::LexBound::Kind;
                    range.min.kind = pick(8) == 0 ? Kind::minimum : Kind::value;
                    range.max.kind = pick(8) == 0 ? Kind::maximum : Kind::value;
                    range.min.value = random_member();
                    range.max.value = random_member();
                    range.min.exclusive = pick(2);
                    range.max.exclusive = pick(2);
                    expected = model_range(model, range);
                    node = zset.nth_in_range(range, n);
                    if (pick(20) == 0) {
                        const std::size_t removed = zset.erase_range(range);
                        check(removed == expected.size(), "erase_range(lex)", step);
                        for (const auto& gone : expected) { model.erase({scores[gone], gone}); scores.erase(gone); }
                        break;
                    }
                } else {
                    SortedSet::ScoreRange range{random_score(), random_score(), pick(2) == 0, pick(2) == 0};
                    if (range.min > range.max && pick(2)) std::swap(range.min, range.max);
                    expected = model_range(model, range);
                    node = zset.nth_in_range(range, n);
                    if (pick(20) == 0) {
                        const std::size_t removed = zset.erase_range(range);
                        check(removed == expected.size(), "erase_range(score)", step);
                        for (const auto& gone : expected) { model.erase({scores[gone], gone}); scores.erase(gone); }
                        break;
                    }
                }
                const long long size = static_cast<long long>(expected.size());
                const long long index = n >= 0 ? n : size + n;
                if (index >= 0 && index < size) {
                    check(node && node->member == expected[static_cast<std::size_t>(index)], "nth_in_range()", step);
                } else {
                    check(node == nullptr, "nth_in_range() outside", step);
                }
                break;
            }
            case 8: {// remove a block of ranks (rarely, so the set stays big)
                if (pick(10) == 0 && !model.empty()) {
                    const std::size_t start = static_cast<std::size_t>(pick(model.size())) + 1;
                    const std::size_t end = std::min<std::size_t>(model.size(), start + static_cast<std::size_t>(pick(5)));
                    std::vector<std::pair<double, std::string>> gone(std::next(model.begin(), static_cast<std::ptrdiff_t>(start - 1)),
                                                                     std::next(model.begin(), static_cast<std::ptrdiff_t>(end)));
                    check(zset.erase_ranks(start, end) == gone.size(), "erase_ranks()", step);
                    for (const auto& item : gone) { model.erase(item); scores.erase(item.second); }
                }
                break;
            }
            default: {// copy and move keep everything
                if (pick(200) == 0) {
                    SortedSet copy(zset);
                    compare_all(copy, model, step);
                    SortedSet moved(std::move(copy));
                    compare_all(moved, model, step);
                }
                break;
            }
            }
            if (step % 5000 == 0 || members == 50) {
                if (members == 50 || step % 20000 == 0) compare_all(zset, model, step);
            }
        }
        compare_all(zset, model, -1);
    }
    if (failures) {
        std::fprintf(stderr, "sorted set test FAILED (%d checks)\n", failures);
        return 1;
    }
    std::printf("Sorted set test passed\n");
    return 0;
}
