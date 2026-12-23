#include "resp_writer.h"

namespace protocol {

std::string encode_bulk_string(const std::string& value) {
    // One allocation of the exact size and one copy of the value. The chain of "+"s
    // reallocated a big value up to twice (a 1 MB GET copied it 3 times).
    const std::string length = std::to_string(value.size());
    std::string encoded;
    encoded.reserve(1 + length.size() + 2 + value.size() + 2);
    encoded += '$';
    encoded += length;
    encoded += "\r\n";
    encoded += value;
    encoded += "\r\n";
    return encoded;
}

std::string encode_integer(std::int64_t value) {
    return ":" + std::to_string(value) + "\r\n";
}

std::string encode_array(const std::vector<std::string>& encoded_elements) {
    std::string reply = "*" + std::to_string(encoded_elements.size()) + "\r\n";
    for (const std::string& element : encoded_elements) {
        reply += element;
    }
    return reply;
}

}  // namespace protocol
