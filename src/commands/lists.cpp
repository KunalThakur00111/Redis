// Lists: LPUSH, RPUSH, LPOP, LRANGE, LMOVE, LMPOP, LPOS, ...

#include "helpers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------------

std::string lpush_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// push elements into the list data structure
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count < 3) return wrong_argument_count(name);
    std::size_t length=0;
    for(std::size_t i=2; i<count; i++){
        auto result = database.lpush(arguments[1],arguments[i]);
        if(result == std::nullopt) return wrong_type_error;

        length=*result;
    }
    return protocol::encode_integer(length);
}

std::string lrange_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 4) return wrong_argument_count(name);

    std::int64_t start = 0;
    std::int64_t stop = 0;
    if(!arithmetic_parse(arguments[2]) || !parse_int64(arguments[2], start) ||
       !arithmetic_parse(arguments[3]) || !parse_int64(arguments[3], stop)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    auto result = database.lrange(arguments[1], start, stop);
    if(result == std::nullopt) return wrong_type_error;

    std::vector<std::string> elements;
    elements.reserve(result->size());
    for(const auto& value : *result){
        elements.emplace_back(protocol::encode_bulk_string(value));
    }

    return protocol::encode_array(elements);
}

std::string rpush_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count < 3) return wrong_argument_count(name);

    std::size_t length = 0;
    for(std::size_t i = 2; i < count; i++){
        auto result = database.rpush(arguments[1], arguments[i]);
        if(result == std::nullopt) return wrong_type_error;
        length = *result;
    }

    return protocol::encode_integer(static_cast<std::int64_t>(length));
}

std::string pop_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2 && count != 3) return wrong_argument_count(name);

    const bool has_count = count == 3;
    std::int64_t pop_count = 1;

    if(has_count){
        if(!arithmetic_parse(arguments[2]) ||
        !parse_int64(arguments[2], pop_count)){
            return "-ERR value is not an integer or out of range\r\n";
        }
        if(pop_count < 0){
            return "-ERR value is out of range, must be positive\r\n";
        }
    }

    auto result = database.pop_list(
        arguments[1],
        static_cast<std::size_t>(pop_count),
        name == "LPOP");

    if(result.wrong_type) return wrong_type_error;

    // Redis uses a null array for the count form and a null bulk string otherwise.
    if(!result.found) return has_count ? "*-1\r\n" : "$-1\r\n";

    if(!has_count){
        return protocol::encode_bulk_string(result.elements[0]);
    }

    std::vector<std::string> encoded_elements;
    encoded_elements.reserve(result.elements.size());
    for(const auto& element : result.elements){
        encoded_elements.push_back(protocol::encode_bulk_string(element));
    }
    return protocol::encode_array(encoded_elements);
}

std::string llen_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 2) return wrong_argument_count(name);

    auto result = database.llen(arguments[1]);
    if(result == std::nullopt) return wrong_type_error;

    return protocol::encode_integer(static_cast<std::int64_t>(*result));
}

std::string lindex_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);
    if(found == database.values.end()) return "$-1\r\n";

    auto* list = storage::value_if<std::deque<std::string>>(found->second.value);
    if(list == nullptr) return wrong_type_error;

    std::int64_t index = 0;
    if(!arithmetic_parse(arguments[2]) ||
    !parse_int64(arguments[2], index)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    const std::int64_t length = static_cast<std::int64_t>(list->size());

    // -1 means the last element, -2 the one before it.
    if(index < 0) index += length;
    if(index < 0 || index >= length) return "$-1\r\n";

    return protocol::encode_bulk_string((*list)[static_cast<std::size_t>(index)]);
}

// LPUSHX / RPUSHX key element...: push only if the list exists. Replies the length.
std::string pushx_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return ":0\r\n";
    for (std::size_t i = 2; i < arguments.size(); i++) {
        if (name == "LPUSHX") list->push_front(arguments[i]);
        else list->push_back(arguments[i]);
    }
    return protocol::encode_integer(static_cast<std::int64_t>(list->size()));
}

std::string lset_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return "-ERR no such key\r\n";
    std::int64_t index = 0;// parsed after the lookup, as in Redis
    if (!parse_integer(arguments[2], index)) return not_integer_error;
    const std::int64_t length = static_cast<std::int64_t>(list->size());
    if (index < 0) index += length;
    if (index < 0 || index >= length) return "-ERR index out of range\r\n";
    (*list)[static_cast<std::size_t>(index)] = arguments[3];
    return "+OK\r\n";
}

// LTRIM key start stop: keep only that range (Redis's index rules).
std::string ltrim_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::int64_t start = 0;
    std::int64_t end = 0;
    if (!parse_integer(arguments[2], start) || !parse_integer(arguments[3], end)) return not_integer_error;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return "+OK\r\n";
    const std::int64_t length = static_cast<std::int64_t>(list->size());
    if (start < 0) start += length;
    if (end < 0) end += length;
    if (start < 0) start = 0;
    std::int64_t remove_left = 0;
    std::int64_t remove_right = 0;
    if (start > end || start >= length) {
        remove_left = length;// everything goes
    } else {
        if (end >= length) end = length - 1;
        remove_left = start;
        remove_right = length - end - 1;
    }
    list->erase(list->begin(), list->begin() + remove_left);
    list->erase(list->end() - std::min<std::int64_t>(remove_right, static_cast<std::int64_t>(list->size())), list->end());
    delete_if_empty(database, arguments[1]);
    return "+OK\r\n";
}

// LREM key count element: count > 0 removes from the head, < 0 from the tail, 0 all.
std::string lrem_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    std::int64_t count = 0;
    const std::string error = parse_ranged(arguments[2], -std::numeric_limits<std::int64_t>::max(),
                                           std::numeric_limits<std::int64_t>::max(), nullptr, count);
    if (!error.empty()) return error;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return ":0\r\n";
    const std::string& element = arguments[3];
    const std::uint64_t limit = count == 0 ? std::numeric_limits<std::uint64_t>::max()
                                           : static_cast<std::uint64_t>(count < 0 ? -count : count);
    std::uint64_t removed = 0;
    if (count >= 0) {
        for (auto it = list->begin(); it != list->end() && removed < limit;) {
            if (*it == element) { it = list->erase(it); removed++; }
            else ++it;
        }
    } else {
        for (std::size_t i = list->size(); i > 0 && removed < limit; i--) {
            if ((*list)[i - 1] == element) { list->erase(list->begin() + static_cast<std::ptrdiff_t>(i - 1)); removed++; }
        }
    }
    delete_if_empty(database, arguments[1]);
    return protocol::encode_integer(static_cast<std::int64_t>(removed));
}

// LINSERT key BEFORE|AFTER pivot element: new length, -1 if no pivot, 0 if no key.
std::string linsert_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    const std::string where = uppercase_ascii(arguments[2]);
    if (where != "BEFORE" && where != "AFTER") return syntax_error;
    bool wrong_type = false;
    List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return ":0\r\n";
    auto pivot = std::find(list->begin(), list->end(), arguments[3]);
    if (pivot == list->end()) return ":-1\r\n";
    if (where == "AFTER") ++pivot;
    list->insert(pivot, arguments[4]);
    return protocol::encode_integer(static_cast<std::int64_t>(list->size()));
}

// "LEFT" / "RIGHT" -> true for LEFT; false with an error for anything else.
bool parse_side(const std::string& text, bool& left) {
    const std::string side = uppercase_ascii(text);
    left = side == "LEFT";
    return left || side == "RIGHT";
}

// Pops one element from `from_left` side of source and pushes it on `to_left` side of
// destination (which may be the same list: a rotation). Replies the element.
std::string move_element(storage::Database& database, const std::string& source_key,
                         const std::string& destination_key, bool from_left, bool to_left) {
    bool wrong_type = false;
    List* source = find_value<List>(database, source_key, wrong_type);
    if (wrong_type) return wrong_type_error;
    if (source == nullptr) return "$-1\r\n";
    List* destination = find_value<List>(database, destination_key, wrong_type);
    if (wrong_type) return wrong_type_error;

    std::string element = from_left ? source->front() : source->back();
    if (from_left) source->pop_front();
    else source->pop_back();
    if (destination == nullptr) {
        if (source_key == destination_key) destination = source;// it was the last element
        else destination = &create_value<List>(database, destination_key);
    }
    if (to_left) destination->push_front(element);
    else destination->push_back(element);
    delete_if_empty(database, source_key);
    return protocol::encode_bulk_string(element);
}

std::string lmove_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    bool from_left = false;
    bool to_left = false;
    if (!parse_side(arguments[3], from_left) || !parse_side(arguments[4], to_left)) return syntax_error;
    return move_element(database, arguments[1], arguments[2], from_left, to_left);
}

std::string rpoplpush_command(const std::string& name, const std::vector<std::string>& arguments,
                              storage::Database& database) {
    (void)name;
    return move_element(database, arguments[1], arguments[2], false, true);
}

// LMPOP numkeys key [key ...] LEFT|RIGHT [COUNT count]: pops from the first non-empty
// list. Replies [key, [elements]], or a null array if all are empty.
std::string lmpop_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    std::int64_t key_count = 0;
    std::string error = parse_ranged(arguments[1], 1, std::numeric_limits<std::int64_t>::max(),
                                     "numkeys should be greater than 0", key_count);
    if (!error.empty()) return error;
    const std::size_t where_index = 1 + static_cast<std::size_t>(key_count) + 1;
    if (static_cast<std::uint64_t>(key_count) >= arguments.size() || where_index >= arguments.size()) return syntax_error;
    bool left = false;
    if (!parse_side(arguments[where_index], left)) return syntax_error;
    std::int64_t count = -1;
    for (std::size_t i = where_index + 1; i < arguments.size(); i++) {
        if (count == -1 && uppercase_ascii(arguments[i]) == "COUNT" && i + 1 < arguments.size()) {
            error = parse_ranged(arguments[++i], 1, std::numeric_limits<std::int64_t>::max(),
                                 "count should be greater than 0", count);
            if (!error.empty()) return error;
        } else {
            return syntax_error;
        }
    }
    if (count == -1) count = 1;

    for (std::size_t k = 2; k < where_index; k++) {
        bool wrong_type = false;
        List* list = find_value<List>(database, arguments[k], wrong_type);
        if (wrong_type) return wrong_type_error;
        if (list == nullptr) continue;
        std::vector<std::string> popped;
        while (!list->empty() && static_cast<std::int64_t>(popped.size()) < count) {
            popped.push_back(left ? list->front() : list->back());
            if (left) list->pop_front();
            else list->pop_back();
        }
        delete_if_empty(database, arguments[k]);
        return protocol::encode_array({protocol::encode_bulk_string(arguments[k]), bulk_array(popped)});
    }
    return "*-1\r\n";
}

// LPOS key element [RANK rank] [COUNT num] [MAXLEN len]: positions of matches.
std::string lpos_command(const std::string& name, const std::vector<std::string>& arguments,
                         storage::Database& database) {
    (void)name;
    std::int64_t rank = 1;
    std::int64_t count = -1;// -1: COUNT not given
    std::int64_t max_length = 0;
    for (std::size_t i = 3; i < arguments.size(); i++) {
        const std::string option = uppercase_ascii(arguments[i]);
        const bool more = i + 1 < arguments.size();
        std::string error;
        if (option == "RANK" && more) {
            error = parse_ranged(arguments[++i], -std::numeric_limits<std::int64_t>::max(),
                                 std::numeric_limits<std::int64_t>::max(), nullptr, rank);
            if (error.empty() && rank == 0) {
                error = "-ERR RANK can't be zero: use 1 to start from the first match, 2 from the second ... "
                        "or use negative to start from the end of the list\r\n";
            }
        } else if (option == "COUNT" && more) {
            error = parse_ranged(arguments[++i], 0, std::numeric_limits<std::int64_t>::max(),
                                 "COUNT can't be negative", count);
        } else if (option == "MAXLEN" && more) {
            error = parse_ranged(arguments[++i], 0, std::numeric_limits<std::int64_t>::max(),
                                 "MAXLEN can't be negative", max_length);
        } else {
            error = syntax_error;
        }
        if (!error.empty()) return error;
    }
    const bool from_tail = rank < 0;
    if (from_tail) rank = -rank;

    bool wrong_type = false;
    const List* list = find_value<List>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    if (list == nullptr) return count != -1 ? "*0\r\n" : "$-1\r\n";

    const std::int64_t length = static_cast<std::int64_t>(list->size());
    std::vector<std::string> positions;
    std::int64_t matches = 0;
    for (std::int64_t step = 0; step < length && (max_length == 0 || step < max_length); step++) {
        const std::int64_t index = from_tail ? length - 1 - step : step;
        if ((*list)[static_cast<std::size_t>(index)] != arguments[2]) continue;
        if (++matches < rank) continue;
        if (count == -1) return protocol::encode_integer(index);
        positions.push_back(protocol::encode_integer(index));
        if (count != 0 && matches - rank + 1 >= count) break;
    }
    if (count == -1) return "$-1\r\n";
    return protocol::encode_array(positions);
}


}  // namespace commands
