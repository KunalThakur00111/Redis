#include "command_handler.h"
#include "command_table.h"

#include "../protocol/resp_writer.h"

#include <cstdint>
#include <string>
#include <optional>
#include <vector>
#include <charconv>
#include <chrono>
#include <limits>
#include <system_error>
#include <variant>
#include <span>
#include <string_view>
#include <unordered_map>

namespace commands {
namespace {

constexpr const char* wrong_type_error = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n";
std::string uppercase_ascii(std::string text) {
    for (char& ch : text) {
        if (ch >= 'a' && ch <= 'z') {
            ch = static_cast<char>(ch - 'a' + 'A');
        }
    }
    return text;
}

std::string lower_ascii(std::string text){
    for (char& ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return text;
}

std::string wrong_argument_count(const std::string& name) {
    return "-ERR wrong number of arguments for '" + lower_ascii(name) + "' command\r\n";
}

bool arithmetic_parse(const std::string& text){
    if(text.empty()) return false;
    if(text.size() == 1 && text[0] == '0') return true;
    if((text[0]>='1' && text[0]<='9')) return true;

    if(text.size() == 1 && text[0] == '-') return false;
    if(text.size() > 1 && text[0] == '-' && text[1]>='1' && text[1] <= '9') return true;

    return false;
}

bool parse_int64(const std::string& text, std::int64_t& value) {
    const char* first = text.data();
    const char* last = first + text.size();

    if (first == last) return false;
    if (*first == '+') {
        first++;
        if (first == last || *first < '0' || *first > '9') return false;
    }

    const auto result = std::from_chars(first, last, value);// it accepts '-' but not '+' that's why we handle that ourselves

    return result.ec == std::errc{} /*an error code; a default value (std::errc{}) means no conversion error.*/
                        && result.ptr == last; // where parsing stops;
}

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

std::string set_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count == 3){
        database.set(arguments[1],arguments[2]); 
        return "+OK\r\n";
    }

    if(count == 4){
        const std::string option = uppercase_ascii(arguments[3]);
        if(option!="NX" && option!="XX"){// "NX" writes only when key don't exits, "XX" writes only when it exits
            return "-ERR syntax error\r\n";
        }
        bool exists = database.find_live(arguments[1])!=database.values.end();
        if((exists && option=="NX") || (!exists && option=="XX")){
            return "$-1\r\n";
        }
        database.set(arguments[1],arguments[2]);
        return "+OK\r\n";
    }

    if(count!=5 && count!=6) return wrong_argument_count(name);

    std::string option = uppercase_ascii(arguments[3]);
    std::string condition;
    std::size_t expiry_value_index = 4;
    if (count == 6) {
        const std::string last_option = uppercase_ascii(arguments[5]);
        if (option == "NX" || option == "XX") {
            condition = option;
            option = uppercase_ascii(arguments[4]);
            expiry_value_index = 5;
        } 
        else if (last_option == "NX" || last_option == "XX") {
            condition = last_option;
        } else {
            return "-ERR syntax error\r\n";
        }
    }
    if(option!="EX" && option!="PX" && option!="EXAT" && option!="PXAT"){// SET mykey hello EX 5       # store "hello" and expire it after 5 seconds
        return "-ERR syntax error\r\n";// SET mykey hello PX 500       # store "hello" and expire it after 500 milliseconds
    }

    std::int64_t duration = 0;
    if(!parse_int64(arguments[expiry_value_index],duration)){
        return "-ERR value is not an integer or out of range\r\n";
    }
    if(duration<=0){
        return "-ERR invalid expire time in 'set' command\r\n";
    }

    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    const std::int64_t available_ms =
        std::numeric_limits<std::int64_t>::max() - now_ms;


    std::int64_t deadline_ms = 0;
    if (option == "EX") {
        if (duration > available_ms / 1000) {
            return "-ERR invalid expire time in 'set' command\r\n";
        }
        deadline_ms = duration*1000 + now_ms; 
    } 
    else if (option == "PX") {
        if(duration > available_ms){
            return "-ERR invalid expire time in 'set' command\r\n";
        }
        deadline_ms = duration + now_ms;
    }
    else if(option == "EXAT"){// sets expiry absolute time in unix seconds
        if (duration > std::numeric_limits<std::int64_t>::max() / 1000) {
            return "-ERR invalid expire time in 'set' command\r\n";
        }
        deadline_ms = duration * 1000;
    }
    else{// PXAT
        deadline_ms = duration;
    }
    if (!condition.empty()) {
        const bool exists = database.find_live(arguments[1]) != database.values.end();
        if ((condition == "NX" && exists) ||
            (condition == "XX" && !exists)) {
            return "$-1\r\n";
        }
    }
    database.set(arguments[1], arguments[2], deadline_ms);
    return "+OK\r\n";
}

std::string mset_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count < 3 || count % 2 == 0) return wrong_argument_count(name);
    // Arguments after MSET alternate between a key and its value.
    for (std::size_t i = 1; i < count; i += 2) {
        database.set(arguments[i],arguments[i+1]);
    }
    return "+OK\r\n";
}

std::string get_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);
    auto found = database.find_live(arguments[1]);
    if (found == database.values.end()) return "$-1\r\n";

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if(stored_string == nullptr) return wrong_type_error;

    return protocol::encode_bulk_string(*stored_string);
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

std::string mget_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count < 2) return wrong_argument_count(name);
    std::vector<std::string> elements;
    elements.reserve(count - 1);
    for (std::size_t i = 1; i < count; i++) {
        auto found = database.find_live(arguments[i]);
        if(found == database.values.end()){
            elements.push_back("$-1\r\n");
            continue;
        }

        auto* stored_string = std::get_if<std::string>(&found->second.value);
        elements.push_back(stored_string == nullptr ? "$-1\r\n" : protocol::encode_bulk_string(*stored_string)); 
    }
    return protocol::encode_array(elements);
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

    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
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

    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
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
    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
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

    return protocol::encode_integer(
        database.expires_at(arguments[1], deadline_ms) ? 1 : 0);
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

std::string getdel_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {// get and delete key
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count!=2) return wrong_argument_count(name);
    auto found = database.find_live(arguments[1]);
    if(found == database.values.end()){
        return "$-1\r\n";
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if (stored_string == nullptr) return wrong_type_error;

    std::string reply = protocol::encode_bulk_string(*stored_string);
    database.erase_entry(found);
    return reply;
}

std::string incr_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);
    if (found == database.values.end()) {
        database.set(arguments[1], "1");
        return protocol::encode_integer(1);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if(stored_string == nullptr) return wrong_type_error;

    std::int64_t value = 0;
    if (!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, value)) {
        return "-ERR value is not an integer or out of range\r\n";
    }
    if (value == std::numeric_limits<std::int64_t>::max()) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value++;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string decr_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if (count != 2) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);
    if (found == database.values.end()) {
        database.set(arguments[1], "-1");
        return protocol::encode_integer(-1);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if(stored_string == nullptr) return wrong_type_error;

    std::int64_t value = 0;
    if (!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, value)) {
        return "-ERR value is not an integer or out of range\r\n";
    }
    if (value == std::numeric_limits<std::int64_t>::min()) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value--;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string incrby_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);

    std::int64_t value = 0;
    if(!arithmetic_parse(arguments[2]) || !parse_int64(arguments[2], value)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    if(found == database.values.end()){
        database.set(arguments[1],arguments[2]);
        return protocol::encode_integer(value);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if (stored_string == nullptr) return wrong_type_error;

    std::int64_t stored_value=0;
    if(!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, stored_value)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    if ((value > 0 && stored_value > std::numeric_limits<std::int64_t>::max() - value) ||
        (value < 0 && stored_value < std::numeric_limits<std::int64_t>::min() - value)) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value = value + stored_value;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

std::string decrby_command([[maybe_unused]] const std::string& name,
                          [[maybe_unused]] const std::vector<std::string>& arguments,
                          [[maybe_unused]] storage::Database& database) {
    [[maybe_unused]] const std::size_t count = arguments.size();
    if(count != 3) return wrong_argument_count(name);

    auto found = database.find_live(arguments[1]);

    std::int64_t value = 0;
    
    if(!arithmetic_parse(arguments[2]) || !parse_int64(arguments[2], value)){
        return "-ERR value is not an integer or out of range\r\n";
    }

    if (value == std::numeric_limits<std::int64_t>::min()) {
        return "-ERR decrement would overflow\r\n";
    }
    value = -value;
    if(found == database.values.end()){
        database.set(arguments[1],std::to_string(value));
        return protocol::encode_integer(value);
    }

    auto* stored_string = std::get_if<std::string>(&found->second.value);
    if (stored_string == nullptr) return wrong_type_error;

    std::int64_t stored_value=0;
    if(!arithmetic_parse(*stored_string) || !parse_int64(*stored_string, stored_value)){
        return "-ERR value is not an integer or out of range\r\n";
    }
    if ((value > 0 && stored_value > std::numeric_limits<std::int64_t>::max() - value) ||
        (value < 0 && stored_value < std::numeric_limits<std::int64_t>::min() - value)) {
        return "-ERR increment or decrement would overflow\r\n";
    }

    value = value + stored_value;
    *stored_string = std::to_string(value);
    return protocol::encode_integer(value);
}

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

    auto* list = std::get_if<std::deque<std::string>>(&found->second.value);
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

}  // namespace

/*
Every command, with the same facts Redis keeps about it (see command_table.h).
Mark a command that changes data as write: the AOF then logs it automatically, and the
command-table test checks that it survives a restart.
*/
const Command command_table[] = {
//   name            arity  flags               first last step  handler
    {"PING",           -1,  0,                   0,  0,  0,  ping_command},
    {"ECHO",            2,  0,                   0,  0,  0,  echo_command},
    {"SET",            -3,  write,               1,  1,  1,  set_command},
    {"MSET",           -3,  write,               1, -1,  2,  mset_command},
    {"GET",             2,  0,                   1,  1,  1,  get_command},
    {"DEL",            -2,  write,               1, -1,  1,  del_command},
    {"EXISTS",         -2,  0,                   1, -1,  1,  exists_command},
    {"DBSIZE",          1,  0,                   0,  0,  0,  dbsize_command},
    {"MGET",           -2,  0,                   1, -1,  1,  mget_command},
    {"EXPIRE",         -3,  write,               1,  1,  1,  expire_command},
    {"PTTL",            2,  0,                   1,  1,  1,  pttl_command},
    {"TTL",             2,  0,                   1,  1,  1,  ttl_command},
    {"PERSIST",         2,  write,               1,  1,  1,  persist_command},
    {"PEXPIRE",        -3,  write,               1,  1,  1,  pexpire_command},
    {"EXPIREAT",       -3,  write,               1,  1,  1,  expireat_command},
    {"PEXPIREAT",      -3,  write,               1,  1,  1,  pexpireat_command},
    {"PEXPIRETIME",     2,  0,                   1,  1,  1,  pexpiretime_command},
    {"EXPIRETIME",      2,  0,                   1,  1,  1,  expiretime_command},
    {"GETDEL",          2,  write,               1,  1,  1,  getdel_command},
    {"INCR",            2,  write,               1,  1,  1,  incr_command},
    {"DECR",            2,  write,               1,  1,  1,  decr_command},
    {"INCRBY",          3,  write,               1,  1,  1,  incrby_command},
    {"DECRBY",          3,  write,               1,  1,  1,  decrby_command},
    {"LPUSH",          -3,  write | short_aof,   1,  1,  1,  lpush_command},
    {"LRANGE",          4,  0,                   1,  1,  1,  lrange_command},
    {"RPUSH",          -3,  write | short_aof,   1,  1,  1,  rpush_command},
    {"LPOP",           -2,  write | short_aof,   1,  1,  1,  pop_command},
    {"RPOP",           -2,  write | short_aof,   1,  1,  1,  pop_command},
    {"LLEN",            2,  0,                   1,  1,  1,  llen_command},
    {"LINDEX",          3,  0,                   1,  1,  1,  lindex_command},
    {"HSET",           -4,  write | short_aof,   1,  1,  1,  hset_command},
    {"HGET",            3,  0,                   1,  1,  1,  hget_command},
    {"HDEL",           -3,  write | short_aof,   1,  1,  1,  hdel_command},
    {"HLEN",            2,  0,                   1,  1,  1,  hlen_command},
    {"SADD",           -3,  write | short_aof,   1,  1,  1,  sadd_command},
    {"SREM",           -3,  write | short_aof,   1,  1,  1,  srem_command},
    {"SISMEMBER",       3,  0,                   1,  1,  1,  sismember_command},
    {"SCARD",           2,  0,                   1,  1,  1,  scard_command},
    {"SMEMBERS",        2,  0,                   1,  1,  1,  smembers_command},
};

const Command* find_command(std::string_view name) {
    // Built once, on first use (thread-safe for a function-local static).
    static const std::unordered_map<std::string_view, const Command*> by_name = [] {
        std::unordered_map<std::string_view, const Command*> map;
        for (const Command& command : command_table) map.emplace(command.name, &command);
        return map;
    }();
    const auto found = by_name.find(name);
    return found == by_name.end() ? nullptr : found->second;
}

std::vector<std::string> command_keys(const Command& command, const std::vector<std::string>& arguments) {
    std::vector<std::string> keys;
    if (command.first_key <= 0) return keys;
    const std::size_t last = command.last_key < 0 ? arguments.size() - 1
                                                  : static_cast<std::size_t>(command.last_key);
    for (std::size_t i = static_cast<std::size_t>(command.first_key);
         i <= last && i < arguments.size(); i += static_cast<std::size_t>(command.key_step)) {
        keys.push_back(arguments[i]);
    }
    return keys;
}

std::span<const Command> all_commands() {
    return command_table;
}

std::string execute_command(const std::vector<std::string>& arguments,
                            storage::Database& database) {
    if (arguments.empty()) {
        return "-ERR empty command\r\n";
    }

    const std::string name = uppercase_ascii(arguments[0]);

    const Command* command = find_command(name);
    if (command == nullptr) return "-ERR unknown command\r\n";
    return command->handler(name, arguments, database);
}
}  // namespace commands
