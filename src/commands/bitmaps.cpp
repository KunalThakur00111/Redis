// Bitmaps: SETBIT, GETBIT, BITCOUNT, BITPOS, BITOP, BITFIELD

#include "helpers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Bitmaps: SETBIT, GETBIT, BITCOUNT, BITPOS, BITOP, BITFIELD and BITFIELD_RO, which work
// on plain strings. Bit 0 is the most significant bit of the first byte. Ported from
// Redis's bitops.c, keeping its argument checks, their order, and its replies.
// ---------------------------------------------------------------------------------

constexpr const char* bit_offset_error = "-ERR bit offset is not an integer or out of range\r\n";

/*
Redis's getBitOffsetFromArgument(): a bit offset whose byte fits in 512 MB. With `bits`
> 0 (BITFIELD), "#n" means the n-th field of that width, so an offset of n * bits.
*/
bool parse_bit_offset(const std::string& text, int bits, std::uint64_t& offset) {
    const bool field_number = bits > 0 && !text.empty() && text[0] == '#';
    std::int64_t value = 0;
    if (!parse_integer(field_number ? text.substr(1) : text, value)) return false;
    // Redis multiplies without an overflow check; wrap around as its build does.
    if (field_number) value = static_cast<std::int64_t>(static_cast<std::uint64_t>(value) * static_cast<std::uint64_t>(bits));
    if (value < 0 || static_cast<std::uint64_t>(value >> 3) >= protocol::max_bulk_length) return false;
    offset = static_cast<std::uint64_t>(value);
    return true;
}

// The string at `key`, grown with \0 bytes so that bit `highest_bit` exists, created if
// missing (Redis's lookupStringForBitCommand()). nullptr if the key holds another type.
std::string* string_for_bits(storage::Database& database, const std::string& key,
                             std::uint64_t highest_bit, bool& grown) {
    bool wrong_type = false;
    std::string* value = find_value<std::string>(database, key, wrong_type);
    if (wrong_type) return nullptr;
    if (value == nullptr) value = &create_value<std::string>(database, key);
    const std::size_t needed = static_cast<std::size_t>(highest_bit >> 3) + 1;
    grown = value->size() < needed;
    if (grown) value->resize(needed, '\0');
    return value;
}

int bit_at(const std::string& text, std::uint64_t offset) {
    const std::uint64_t byte = offset >> 3;
    if (byte >= text.size()) return 0;
    return (static_cast<unsigned char>(text[byte]) >> (7 - (offset & 7))) & 1;
}

// SETBIT key offset 0|1: replies with the bit's old value.
std::string setbit_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    std::uint64_t offset = 0;
    if (!parse_bit_offset(arguments[2], 0, offset)) return bit_offset_error;
    std::int64_t on = 0;
    if (!parse_integer(arguments[3], on) || (on & ~1)) return "-ERR bit is not an integer or out of range\r\n";

    bool grown = false;
    std::string* value = string_for_bits(database, arguments[1], offset, grown);
    if (value == nullptr) return wrong_type_error;
    const int old = bit_at(*value, offset);
    unsigned char& byte = reinterpret_cast<unsigned char&>((*value)[offset >> 3]);
    const int shift = 7 - static_cast<int>(offset & 7);
    byte = static_cast<unsigned char>((byte & ~(1 << shift)) | (on << shift));
    return old ? ":1\r\n" : ":0\r\n";
}

// GETBIT key offset: 0 past the end of the string or for a missing key.
std::string getbit_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    std::uint64_t offset = 0;
    if (!parse_bit_offset(arguments[2], 0, offset)) return bit_offset_error;
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    return value && bit_at(*value, offset) ? ":1\r\n" : ":0\r\n";
}

/*
The byte range of BITCOUNT and BITPOS, as Redis computes it: start and end are bytes, or
bits with BIT. Negative ones count from the end. For BIT, the bits of the first and last
byte that are outside the range come back as masks (set bits = outside).
*/
struct BitRange {
    std::int64_t start = 0;
    std::int64_t end = 0;
    unsigned char first_mask = 0;// bits of byte `start` before the range
    unsigned char last_mask = 0;// bits of byte `end` after the range
};

void clamp_bit_range(BitRange& range, std::int64_t length, bool in_bits) {
    if (in_bits) length <<= 3;
    if (range.start < 0) range.start += length;
    if (range.end < 0) range.end += length;
    if (range.start < 0) range.start = 0;
    if (range.end < 0) range.end = 0;
    if (range.end >= length) range.end = length - 1;
    if (in_bits && range.start <= range.end) {
        range.first_mask = static_cast<unsigned char>(~((1 << (8 - (range.start & 7))) - 1) & 0xff);
        range.last_mask = static_cast<unsigned char>((1 << (7 - (range.end & 7))) - 1);
        range.start >>= 3;
        range.end >>= 3;
    }
}

// Parses BIT or BYTE (any case) into in_bits; false for anything else.
bool parse_bit_unit(const std::string& text, bool& in_bits) {
    const std::string unit = uppercase_ascii(text);
    if (unit != "BIT" && unit != "BYTE") return false;
    in_bits = unit == "BIT";
    return true;
}

// Set bits in `count` bytes, 8 bytes at a time (as Redis's redisPopcount() does too).
// always_inline: the body is built into each caller below, once plain and once with the
// CPU's POPCNT instruction. The build targets plain x86-64, where std::popcount is a slow
// sequence of shifts and masks (BITCOUNT was 20% slower than Redis on a 12.5 KB value),
// so popcount() uses the POPCNT copy when the CPU has it. (Not target_clones: its chooser
// runs inside the dynamic loader, before a sanitizer build is ready, and crashed TSan.)
[[gnu::always_inline]] inline std::int64_t count_set_bits(const unsigned char* bytes, std::int64_t count) {
    std::int64_t total = 0;
    std::int64_t i = 0;
    for (; i + 8 <= count; i += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, bytes + i, 8);// memcpy: the bytes need not be aligned
        total += std::popcount(word);
    }
    for (; i < count; i++) total += std::popcount(bytes[i]);
    return total;
}

#if defined(__x86_64__) && defined(__GNUC__)
[[gnu::target("popcnt")]] std::int64_t count_set_bits_popcnt(const unsigned char* bytes, std::int64_t count) {
    return count_set_bits(bytes, count);
}
#endif

std::int64_t popcount(const unsigned char* bytes, std::int64_t count) {
#if defined(__x86_64__) && defined(__GNUC__)
    static const bool has_popcnt = __builtin_cpu_supports("popcnt");
    if (has_popcnt) return count_set_bits_popcnt(bytes, count);
#endif
    return count_set_bits(bytes, count);
}

// BITCOUNT key [start end [BIT|BYTE]]
std::string bitcount_command(const std::string& name, const std::vector<std::string>& arguments,
                             storage::Database& database) {
    (void)name;
    BitRange range;
    bool in_bits = false;
    const std::size_t count = arguments.size();
    if (count == 4 || count == 5) {
        if (!parse_integer(arguments[2], range.start) || !parse_integer(arguments[3], range.end)) return not_integer_error;
        if (count == 5 && !parse_bit_unit(arguments[4], in_bits)) return syntax_error;
    } else if (count != 2) {
        return syntax_error;
    }
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    const std::int64_t length = value ? static_cast<std::int64_t>(value->size()) : 0;
    if (count == 2) {
        range.end = length - 1;
    } else {
        if (range.start < 0 && range.end < 0 && range.start > range.end) return ":0\r\n";
        clamp_bit_range(range, length, in_bits);
    }
    if (value == nullptr || range.start > range.end) return ":0\r\n";

    const auto* bytes = reinterpret_cast<const unsigned char*>(value->data());
    std::int64_t total = popcount(bytes + range.start, range.end - range.start + 1);
    // Take away the bits of the edge bytes that are outside the range.
    total -= std::popcount(static_cast<unsigned char>(bytes[range.start] & range.first_mask));
    total -= std::popcount(static_cast<unsigned char>(bytes[range.end] & range.last_mask));
    return protocol::encode_integer(total);
}

/*
Redis's redisBitpos(): the position of the first `bit` in `count` bytes. Looking for a
1 that is not there gives -1; looking for a 0 in all-ones bytes gives count * 8, the
first bit after them (the string is treated as followed by zeros).
*/
std::int64_t first_bit(const unsigned char* bytes, std::int64_t count, int bit) {
    const unsigned char skip = bit ? 0x00 : 0xff;
    for (std::int64_t i = 0; i < count; i++) {
        if (bytes[i] == skip) continue;
        for (int j = 0; j < 8; j++) {
            if (((bytes[i] >> (7 - j)) & 1) == bit) return i * 8 + j;
        }
    }
    return bit ? -1 : count * 8;
}

// BITPOS key 0|1 [start [end [BIT|BYTE]]]
std::string bitpos_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    std::int64_t bit = 0;
    if (!parse_integer(arguments[2], bit)) return not_integer_error;
    if (bit != 0 && bit != 1) return "-ERR The bit argument must be 1 or 0.\r\n";

    BitRange range;
    bool in_bits = false;
    bool end_given = false;
    const std::size_t count = arguments.size();
    if (count >= 4 && count <= 6) {
        if (!parse_integer(arguments[3], range.start)) return not_integer_error;
        if (count == 6 && !parse_bit_unit(arguments[5], in_bits)) return syntax_error;
        if (count >= 5) {
            if (!parse_integer(arguments[4], range.end)) return not_integer_error;
            end_given = true;
        }
    } else if (count != 3) {
        return syntax_error;
    }
    bool wrong_type = false;
    const std::string* value = find_value<std::string>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    const std::int64_t length = value ? static_cast<std::int64_t>(value->size()) : 0;
    if (count == 3) {
        range.end = length - 1;
    } else {
        if (count < 5) range.end = in_bits ? (length << 3) + 7 : length - 1;
        clamp_bit_range(range, length, in_bits);
    }
    // A missing key is an endless run of 0 bits.
    if (value == nullptr) return bit ? ":-1\r\n" : ":0\r\n";
    if (range.start > range.end) return ":-1\r\n";

    const auto* bytes = reinterpret_cast<const unsigned char*>(value->data());
    std::int64_t start = range.start;
    std::int64_t remaining = range.end - range.start + 1;
    std::int64_t position = -1;
    // The same three steps as Redis: the first byte with its outside bits masked, the
    // middle bytes, then the last byte masked. Each step stops on a real find.
    const auto masked = [&](std::int64_t at, unsigned char mask) {
        return static_cast<unsigned char>(bit ? bytes[at] & ~mask : bytes[at] | mask);
    };
    bool done = false;
    if (range.first_mask) {
        unsigned char byte = masked(start, range.first_mask);
        if (range.last_mask && remaining == 1) byte = static_cast<unsigned char>(bit ? byte & ~range.last_mask : byte | range.last_mask);
        position = first_bit(&byte, 1, static_cast<int>(bit));
        if (remaining == 1 || (position != -1 && position != 8)) done = true;
        else { start++; remaining--; }
    }
    if (!done) {
        const std::int64_t middle = remaining - (range.last_mask ? 1 : 0);
        if (middle > 0) {
            position = first_bit(bytes + start, middle, static_cast<int>(bit));
            if (remaining == middle || (position != -1 && position != middle << 3)) done = true;
            else { start += middle; remaining -= middle; }
        }
    }
    if (!done) {
        const unsigned char byte = masked(range.end, range.last_mask);
        position = first_bit(&byte, 1, static_cast<int>(bit));
    }
    // With an explicit end, a 0 found only past the range does not count.
    if (end_given && bit == 0 && position == remaining << 3) return ":-1\r\n";
    if (position != -1) position += start << 3;
    return protocol::encode_integer(position);
}

// BITOP AND|OR|XOR|NOT|DIFF|DIFF1|ANDOR|ONE destkey key [key ...]: the result is as long
// as the longest input (shorter ones count as \0 bytes); an empty result deletes destkey.
std::string bitop_command(const std::string& name, const std::vector<std::string>& arguments,
                          storage::Database& database) {
    (void)name;
    const std::string operation = uppercase_ascii(arguments[1]);
    static const std::vector<std::string> operations = {"AND", "OR", "XOR", "NOT", "DIFF", "DIFF1", "ANDOR", "ONE"};
    if (std::find(operations.begin(), operations.end(), operation) == operations.end()) return syntax_error;
    if (operation == "NOT" && arguments.size() != 4) return "-ERR BITOP NOT must be called with a single source key.\r\n";
    const bool first_against_rest = operation == "DIFF" || operation == "DIFF1" || operation == "ANDOR";
    if (first_against_rest && arguments.size() < 5) {
        return "-ERR BITOP " + operation + " must be called with at least two source keys.\r\n";
    }

    std::vector<const std::string*> sources;
    std::size_t longest = 0;
    for (std::size_t i = 3; i < arguments.size(); i++) {
        bool wrong_type = false;
        const std::string* value = find_value<std::string>(database, arguments[i], wrong_type);
        if (wrong_type) return wrong_type_error;
        sources.push_back(value);
        if (value) longest = std::max(longest, value->size());
    }

    // The operation as a number, so the loop below does not compare strings per byte.
    enum { op_and, op_or, op_xor, op_not, op_diff, op_diff1, op_andor, op_one };
    const int op = static_cast<int>(std::find(operations.begin(), operations.end(), operation) - operations.begin());
    std::string result(longest, '\0');
    const auto byte_of = [&](std::size_t source, std::size_t at) -> unsigned char {
        const std::string* value = sources[source];
        return value && at < value->size() ? static_cast<unsigned char>((*value)[at]) : 0;
    };
    for (std::size_t at = 0; at < longest; at++) {
        unsigned char output = byte_of(0, at);
        if (op == op_not) output = static_cast<unsigned char>(~output);
        unsigned char others = 0;// DIFF, DIFF1, ANDOR: OR of all keys but the first
        unsigned char seen_twice = 0;// ONE: bits set in more than one key
        for (std::size_t source = 1; source < sources.size(); source++) {
            const unsigned char byte = byte_of(source, at);
            switch (op) {
            case op_and: output &= byte; break;
            case op_or: output |= byte; break;
            case op_xor: output ^= byte; break;
            case op_one:
                seen_twice |= output & byte;
                output ^= byte;
                output &= static_cast<unsigned char>(~seen_twice);
                break;
            default: others |= byte; break;// DIFF, DIFF1, ANDOR
            }
        }
        if (op == op_diff) output &= static_cast<unsigned char>(~others);
        else if (op == op_diff1) output = static_cast<unsigned char>(~output & others);
        else if (op == op_andor) output &= others;
        result[at] = static_cast<char>(output);
    }

    if (longest == 0) {
        database.erase_live(arguments[2]);
    } else {
        store_value(database, arguments[2], std::move(result));
    }
    return protocol::encode_integer(static_cast<std::int64_t>(longest));
}

// The `bits`-wide field at bit `offset`, as an unsigned number (0 past the end).
std::uint64_t get_field(const std::string& text, std::uint64_t offset, int bits) {
    std::uint64_t value = 0;
    for (int i = 0; i < bits; i++) value = (value << 1) | static_cast<std::uint64_t>(bit_at(text, offset + i));
    return value;
}

std::int64_t get_signed_field(const std::string& text, std::uint64_t offset, int bits) {
    std::uint64_t value = get_field(text, offset, bits);
    if (bits < 64 && (value & (std::uint64_t{1} << (bits - 1)))) value |= ~std::uint64_t{0} << bits;// sign-extend
    return static_cast<std::int64_t>(value);
}

// Writes the low `bits` bits of `value` (the string is long enough already).
void set_field(std::string& text, std::uint64_t offset, int bits, std::uint64_t value) {
    for (int i = 0; i < bits; i++) {
        const int bit = static_cast<int>((value >> (bits - 1 - i)) & 1);
        unsigned char& byte = reinterpret_cast<unsigned char&>(text[(offset + i) >> 3]);
        const int shift = 7 - static_cast<int>((offset + i) & 7);
        byte = static_cast<unsigned char>((byte & ~(1 << shift)) | (bit << shift));
    }
}

enum class Overflow { wrap, sat, fail };

/*
Redis's checkUnsignedBitfieldOverflow() / checkSignedBitfieldOverflow(): 0 when value +
increment fits in `bits` bits, otherwise 1 (too big) or -1 (too small), with `limit` set
to what WRAP or SAT store. Arithmetic is done unsigned, where C's would overflow.
*/
int unsigned_overflow(std::uint64_t value, std::int64_t increment, int bits, Overflow overflow, std::uint64_t& limit) {
    const std::uint64_t max = bits == 64 ? UINT64_MAX : (std::uint64_t{1} << bits) - 1;
    const std::int64_t max_increment = static_cast<std::int64_t>(max - value);
    const std::int64_t min_increment = static_cast<std::int64_t>(std::uint64_t{0} - value);
    const auto wrapped = [&] { return (value + static_cast<std::uint64_t>(increment)) & ~(~std::uint64_t{0} << bits); };
    if (value > max || (increment > 0 && increment > max_increment)) {
        if (overflow == Overflow::wrap) limit = wrapped();
        else if (overflow == Overflow::sat) limit = max;
        return 1;
    }
    if (increment < 0 && increment < min_increment) {
        if (overflow == Overflow::wrap) { limit = wrapped(); return 1; }// as Redis: wrap reports 1
        if (overflow == Overflow::sat) limit = 0;
        return -1;
    }
    return 0;
}

int signed_overflow(std::int64_t value, std::int64_t increment, int bits, Overflow overflow, std::int64_t& limit) {
    const std::int64_t max = bits == 64 ? INT64_MAX : (std::int64_t{1} << (bits - 1)) - 1;
    const std::int64_t min = -max - 1;
    const std::int64_t max_increment = static_cast<std::int64_t>(static_cast<std::uint64_t>(max) - static_cast<std::uint64_t>(value));
    const std::int64_t min_increment = static_cast<std::int64_t>(static_cast<std::uint64_t>(min) - static_cast<std::uint64_t>(value));
    const auto wrapped = [&] {
        std::uint64_t sum = static_cast<std::uint64_t>(value) + static_cast<std::uint64_t>(increment);
        if (bits < 64) {
            const std::uint64_t mask = ~std::uint64_t{0} << bits;
            if (sum & (std::uint64_t{1} << (bits - 1))) sum |= mask;
            else sum &= ~mask;
        }
        return static_cast<std::int64_t>(sum);
    };
    if (value > max || (bits != 64 && increment > max_increment) ||
        (value >= 0 && increment > 0 && increment > max_increment)) {
        if (overflow == Overflow::wrap) limit = wrapped();
        else if (overflow == Overflow::sat) limit = max;
        return 1;
    }
    if (value < min || (bits != 64 && increment < min_increment) ||
        (value < 0 && increment < 0 && increment < min_increment)) {
        if (overflow == Overflow::wrap) { limit = wrapped(); return 1; }
        if (overflow == Overflow::sat) limit = min;
        return -1;
    }
    return 0;
}

struct BitfieldOperation {
    enum Kind { get, set, incrby } kind;
    std::uint64_t offset;
    std::int64_t value;// SET's value or INCRBY's increment
    Overflow overflow;
    int bits;
    bool is_signed;
};

// A type like i16 or u8: i1..i64, u1..u63. Redis reads the digits as a C string, so
// they end at a \0 byte.
bool parse_bitfield_type(const std::string& text, bool& is_signed, int& bits) {
    if (text.empty() || (text[0] != 'i' && text[0] != 'u')) return false;
    is_signed = text[0] == 'i';
    const std::string digits = text.substr(1, text.find('\0', 1) == std::string::npos ? std::string::npos : text.find('\0', 1) - 1);
    std::int64_t value = 0;
    if (!parse_integer(digits, value) || value < 1 || value > (is_signed ? 64 : 63)) return false;
    bits = static_cast<int>(value);
    return true;
}

/*
BITFIELD key [GET type offset] [SET type offset value] [INCRBY type offset increment]
[OVERFLOW WRAP|SAT|FAIL] ...; BITFIELD_RO allows GET only. All arguments are checked
before anything runs; then the operations run in order, one reply each. A SET or INCRBY
that overflows under FAIL writes nothing and replies nil.
*/
std::string bitfield_command(const std::string& name, const std::vector<std::string>& arguments,
                             storage::Database& database) {
    std::vector<BitfieldOperation> operations;
    Overflow overflow = Overflow::wrap;
    bool read_only = true;
    std::uint64_t highest_bit = 0;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        const std::size_t remaining = arguments.size() - i - 1;
        const std::string word = uppercase_ascii(arguments[i]);
        BitfieldOperation operation{};
        if (word == "GET" && remaining >= 2) operation.kind = BitfieldOperation::get;
        else if (word == "SET" && remaining >= 3) operation.kind = BitfieldOperation::set;
        else if (word == "INCRBY" && remaining >= 3) operation.kind = BitfieldOperation::incrby;
        else if (word == "OVERFLOW" && remaining >= 1) {
            const std::string type = uppercase_ascii(arguments[++i]);
            if (type == "WRAP") overflow = Overflow::wrap;
            else if (type == "SAT") overflow = Overflow::sat;
            else if (type == "FAIL") overflow = Overflow::fail;
            else return "-ERR Invalid OVERFLOW type specified\r\n";
            continue;
        } else {
            return syntax_error;
        }
        if (!parse_bitfield_type(arguments[i + 1], operation.is_signed, operation.bits)) {
            return "-ERR Invalid bitfield type. Use something like i16 u8. Note that u64 is not supported but i64 is.\r\n";
        }
        if (!parse_bit_offset(arguments[i + 2], operation.bits, operation.offset)) return bit_offset_error;
        if (operation.kind != BitfieldOperation::get) {
            read_only = false;
            highest_bit = std::max(highest_bit, operation.offset + static_cast<std::uint64_t>(operation.bits) - 1);
            if (!parse_integer(arguments[i + 3], operation.value)) return not_integer_error;
        }
        operation.overflow = overflow;
        operations.push_back(operation);
        i += operation.kind == BitfieldOperation::get ? 2 : 3;
    }

    std::string* value = nullptr;
    bool grown = false;
    if (read_only) {
        bool wrong_type = false;
        value = find_value<std::string>(database, arguments[1], wrong_type);
        if (wrong_type) return wrong_type_error;
    } else {
        if (name == "BITFIELD_RO") return "-ERR BITFIELD_RO only supports the GET subcommand\r\n";
        value = string_for_bits(database, arguments[1], highest_bit, grown);
        if (value == nullptr) return wrong_type_error;
    }

    std::vector<std::string> replies;
    static const std::string empty;
    for (const BitfieldOperation& operation : operations) {
        const std::string& text = value ? *value : empty;
        if (operation.kind == BitfieldOperation::get) {
            replies.push_back(protocol::encode_integer(operation.is_signed
                ? get_signed_field(text, operation.offset, operation.bits)
                : static_cast<std::int64_t>(get_field(text, operation.offset, operation.bits))));
            continue;
        }
        const bool incrby = operation.kind == BitfieldOperation::incrby;
        int overflowed = 0;
        std::uint64_t stored = 0;
        std::int64_t reply = 0;
        if (operation.is_signed) {
            const std::int64_t old = get_signed_field(text, operation.offset, operation.bits);
            std::int64_t limit = 0;
            std::int64_t next = 0;
            if (incrby) {
                overflowed = signed_overflow(old, operation.value, operation.bits, operation.overflow, limit);
                next = overflowed ? limit : static_cast<std::int64_t>(static_cast<std::uint64_t>(old) + static_cast<std::uint64_t>(operation.value));
                reply = next;
            } else {
                next = operation.value;
                overflowed = signed_overflow(next, 0, operation.bits, operation.overflow, limit);
                if (overflowed) next = limit;
                reply = old;
            }
            stored = static_cast<std::uint64_t>(next);
        } else {
            const std::uint64_t old = get_field(text, operation.offset, operation.bits);
            std::uint64_t limit = 0;
            std::uint64_t next = 0;
            if (incrby) {
                next = old + static_cast<std::uint64_t>(operation.value);
                overflowed = unsigned_overflow(old, operation.value, operation.bits, operation.overflow, limit);
                if (overflowed) next = limit;
                reply = static_cast<std::int64_t>(next);
            } else {
                next = static_cast<std::uint64_t>(operation.value);
                overflowed = unsigned_overflow(next, 0, operation.bits, operation.overflow, limit);
                if (overflowed) next = limit;
                reply = static_cast<std::int64_t>(old);
            }
            stored = next;
        }
        if (overflowed && operation.overflow == Overflow::fail) {
            replies.push_back("$-1\r\n");
        } else {
            replies.push_back(protocol::encode_integer(reply));
            set_field(*value, operation.offset, operation.bits, stored);
        }
    }
    return protocol::encode_array(replies);
}


}  // namespace commands
