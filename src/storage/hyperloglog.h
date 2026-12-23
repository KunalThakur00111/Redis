#pragma once

/*
HyperLogLog, stored in a plain string exactly as Redis stores it (a port of Redis's
hyperloglog.c), so PFCOUNT gives Redis's estimates and a HyperLogLog copied from Redis
(GET there, SET here) works here, and the other way round.

The string is a 16-byte header, then the registers:

    "HYLL"  encoding (0 dense, 1 sparse)  3 unused bytes  cached count (8 bytes, LE)

There are 16384 registers. Each holds the longest run of zero bits (plus one) seen in
the hashes of the elements that map to it.
- dense: 6 bits per register, 12288 bytes.
- sparse: run-length opcodes, for HyperLogLogs with few elements:
    ZERO   00xxxxxx           1..64 registers that are 0
    XZERO  01xxxxxx yyyyyyyy  1..16384 registers that are 0
    VAL    1vvvvvxx           1..4 registers that are 1..32
  A sparse string becomes dense when it would pass 3000 bytes (Redis's default
  hll-sparse-max-bytes) or a register needs a value over 32.
The top bit of the cached count's last byte set means "cache not valid".
*/

#include <cmath>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

namespace storage::hll {

constexpr int precision = 14;
constexpr int registers = 1 << precision;// 16384
constexpr int q = 64 - precision;// hash bits used for the run of zeros
constexpr int register_bits = 6;
constexpr int register_max = (1 << register_bits) - 1;
constexpr std::size_t header_size = 16;
constexpr std::size_t dense_size = header_size + (registers * register_bits + 7) / 8;
constexpr std::uint8_t dense = 0;
constexpr std::uint8_t sparse = 1;
constexpr std::size_t sparse_max_bytes = 3000;

constexpr const char* invalid_error = "-INVALIDOBJ Corrupted HLL object detected\r\n";
constexpr const char* not_hll_error = "-WRONGTYPE Key is not a valid HyperLogLog string value.\r\n";

// MurmurHash64A, as Redis has it (little-endian reads).
inline std::uint64_t murmur64a(const unsigned char* data, std::size_t length, std::uint64_t seed) {
    const std::uint64_t m = 0xc6a4a7935bd1e995ULL;
    const int r = 47;
    std::uint64_t h = seed ^ (length * m);
    const unsigned char* end = data + (length - (length & 7));
    while (data != end) {
        std::uint64_t k = 0;
        std::memcpy(&k, data, 8);
        k *= m;
        k ^= k >> r;
        k *= m;
        h ^= k;
        h *= m;
        data += 8;
    }
    switch (length & 7) {
    case 7: h ^= std::uint64_t{data[6]} << 48; [[fallthrough]];
    case 6: h ^= std::uint64_t{data[5]} << 40; [[fallthrough]];
    case 5: h ^= std::uint64_t{data[4]} << 32; [[fallthrough]];
    case 4: h ^= std::uint64_t{data[3]} << 24; [[fallthrough]];
    case 3: h ^= std::uint64_t{data[2]} << 16; [[fallthrough]];
    case 2: h ^= std::uint64_t{data[1]} << 8; [[fallthrough]];
    case 1: h ^= std::uint64_t{data[0]};
            h *= m;
    }
    h ^= h >> r;
    h *= m;
    h ^= h >> r;
    return h;
}

// Redis's hllPatLen(): which register an element goes to, and its count (1..51).
inline int pattern_length(std::string_view element, long& index) {
    std::uint64_t hash = murmur64a(reinterpret_cast<const unsigned char*>(element.data()), element.size(), 0xadc83b19ULL);
    index = static_cast<long>(hash & (registers - 1));
    hash >>= precision;
    hash |= std::uint64_t{1} << q;// so the count is at most q + 1
    return __builtin_ctzll(hash) + 1;
}

inline unsigned char* bytes(std::string& text) { return reinterpret_cast<unsigned char*>(text.data()); }
inline const unsigned char* bytes(const std::string& text) { return reinterpret_cast<const unsigned char*>(text.data()); }
inline std::uint8_t encoding(const std::string& text) { return bytes(text)[4]; }

// ---- dense registers: 6 bits each, the low bits first ----

// A register in `p` (the 12288 register bytes). The byte after the last one is read as
// 0 (Redis reads its string's \0 terminator there).
inline int dense_get(const unsigned char* p, long index) {
    const unsigned long byte = static_cast<unsigned long>(index) * register_bits / 8;
    const unsigned long shift = static_cast<unsigned long>(index) * register_bits & 7;
    const unsigned long b0 = p[byte];
    const unsigned long b1 = byte + 1 < dense_size - header_size ? p[byte + 1] : 0;
    return static_cast<int>(((b0 >> shift) | (b1 << (8 - shift))) & register_max);
}

inline void dense_put(unsigned char* p, long index, int value) {
    const unsigned long byte = static_cast<unsigned long>(index) * register_bits / 8;
    const unsigned long shift = static_cast<unsigned long>(index) * register_bits & 7;
    const unsigned long v = static_cast<unsigned long>(value);
    p[byte] = static_cast<unsigned char>((p[byte] & ~(register_max << shift)) | (v << shift));
    if (byte + 1 < dense_size - header_size) {// the last register never reaches past its byte
        p[byte + 1] = static_cast<unsigned char>((p[byte + 1] & ~(register_max >> (8 - shift))) | (v >> (8 - shift)));
    }
}

// All 16384 dense registers into one byte each, 4 registers per 3 bytes (much faster
// than dense_get() one by one; Redis unrolls this the same way).
inline void dense_unpack(const unsigned char* p, unsigned char* out) {
    for (int i = 0; i < registers; i += 4, p += 3) {
        out[i] = p[0] & 63;
        out[i + 1] = static_cast<unsigned char>((p[0] >> 6 | p[1] << 2) & 63);
        out[i + 2] = static_cast<unsigned char>((p[1] >> 4 | p[2] << 4) & 63);
        out[i + 3] = static_cast<unsigned char>(p[2] >> 2);
    }
}

// The other way: registers of one byte each (all <= 63) into the dense bytes.
inline void dense_pack(const unsigned char* in, unsigned char* p) {
    for (int i = 0; i < registers; i += 4, p += 3) {
        p[0] = static_cast<unsigned char>(in[i] | in[i + 1] << 6);
        p[1] = static_cast<unsigned char>(in[i + 1] >> 2 | in[i + 2] << 4);
        p[2] = static_cast<unsigned char>(in[i + 2] >> 4 | in[i + 3] << 2);
    }
}

// Raises a register to `count` if that is higher. 1 if it changed.
inline int dense_set(unsigned char* p, long index, int count) {
    if (count <= dense_get(p, index)) return 0;
    dense_put(p, index, count);
    return 1;
}

// ---- sparse opcodes ----

inline bool is_zero(unsigned char op) { return (op & 0xc0) == 0; }
inline bool is_xzero(unsigned char op) { return (op & 0xc0) == 0x40; }
inline bool is_val(unsigned char op) { return op & 0x80; }
inline int zero_length(unsigned char op) { return (op & 0x3f) + 1; }
inline int xzero_length(const unsigned char* p) { return (((p[0] & 0x3f) << 8) | p[1]) + 1; }
inline int val_value(unsigned char op) { return ((op >> 2) & 0x1f) + 1; }
inline int val_length(unsigned char op) { return (op & 0x3) + 1; }
inline unsigned char val_op(int value, int length) { return static_cast<unsigned char>(((value - 1) << 2 | (length - 1)) | 0x80); }

inline void cache_invalidate(std::string& text) { bytes(text)[15] |= 0x80; }
inline bool cache_valid(const std::string& text) { return (bytes(text)[15] & 0x80) == 0; }

inline std::uint64_t cache_get(const std::string& text) {
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; i--) value = (value << 8) | bytes(text)[8 + i];
    return value;
}

inline void cache_put(std::string& text, std::uint64_t value) {
    for (int i = 0; i < 8; i++) bytes(text)[8 + i] = static_cast<unsigned char>(value >> (8 * i));
}

// Redis's isHLLObjectOrReply() checks for a string: the magic, a known encoding, and
// the exact length when dense.
inline bool is_valid(const std::string& text) {
    if (text.size() < header_size || text.compare(0, 4, "HYLL") != 0) return false;
    if (encoding(text) > sparse) return false;
    return encoding(text) != dense || text.size() == dense_size;
}

// A new, empty HyperLogLog: sparse, one XZERO opcode of 16384 registers, cache 0.
inline std::string create() {
    std::string text(header_size + 2, '\0');
    std::memcpy(text.data(), "HYLL", 4);
    text[4] = static_cast<char>(sparse);
    const int length = registers - 1;
    text[header_size] = static_cast<char>((length >> 8) | 0x40);
    text[header_size + 1] = static_cast<char>(length & 0xff);
    return text;
}

/*
Calls visit(first register, run length, value) for each opcode of a sparse string.
False if the opcodes cover more or fewer than 16384 registers (a corrupted string).
*/
template<class Visit>
bool walk_sparse(const std::string& text, Visit visit) {
    const unsigned char* p = bytes(text) + header_size;
    const unsigned char* end = bytes(text) + text.size();
    int index = 0;
    while (p < end) {
        int length = 0;
        int value = 0;
        if (is_zero(*p)) { length = zero_length(*p); p++; }
        else if (is_xzero(*p)) { length = xzero_length(p); p += 2; }
        else { length = val_length(*p); value = val_value(*p); p++; }
        if (length + index > registers) return false;
        visit(index, length, value);
        index += length;
    }
    return index == registers;
}

// Redis's hllSparseToDense(). False (and nothing changed) if the sparse string is corrupted.
inline bool to_dense(std::string& text) {
    if (encoding(text) == dense) return true;
    std::string result(dense_size, '\0');
    std::memcpy(result.data(), text.data(), header_size);// magic, unused bytes, cache
    result[4] = static_cast<char>(dense);
    unsigned char* p = bytes(result) + header_size;
    const bool valid = walk_sparse(text, [&](int first, int length, int value) {
        if (value) for (int i = 0; i < length; i++) dense_put(p, first + i, value);
    });
    if (!valid) return false;
    text = std::move(result);
    return true;
}

/*
Redis's hllSparseSet(): raise register `index` to `count` in a sparse string, editing
the opcodes in place (the split of one opcode into up to three, then merging equal VAL
neighbours), so the bytes come out exactly as Redis's. Promotes to dense when needed.
Returns 1 if changed, 0 if not, -1 if the string is corrupted.
*/
inline int sparse_set(std::string& text, long index, int count) {
    const auto promote = [&]() {
        if (!to_dense(text)) return -1;
        dense_set(bytes(text) + header_size, index, count);
        return 1;
    };
    if (count > 32) return promote();

    // Step 1: find the opcode that covers the register.
    std::size_t p = header_size;
    std::size_t end = text.size();
    long first = 0;
    long span = 0;
    std::size_t previous = std::string::npos;
    while (p < end) {
        const unsigned char op = bytes(text)[p];
        std::size_t op_length = 1;
        if (is_zero(op)) span = zero_length(op);
        else if (is_val(op)) span = val_length(op);
        else { span = xzero_length(bytes(text) + p); op_length = 2; }
        if (index <= first + span - 1) break;
        previous = p;
        p += op_length;
        first += span;
    }
    if (span == 0 || p >= end) return -1;

    const unsigned char op = bytes(text)[p];
    const bool zero = is_zero(op);
    const bool xzero = is_xzero(op);
    const long run = zero ? zero_length(op) : xzero ? xzero_length(bytes(text) + p) : val_length(op);

    // Step 2: the easy cases, then the split.
    bool updated = false;
    if (!zero && !xzero) {
        if (val_value(op) >= count) return 0;
        if (run == 1) { bytes(text)[p] = val_op(count, 1); updated = true; }
    }
    if (!updated && zero && run == 1) { bytes(text)[p] = val_op(count, 1); updated = true; }
    if (!updated) {
        unsigned char sequence[5];
        int n = 0;
        const long last = first + span - 1;
        const auto zeros = [&](long length) {
            if (length > 64) {
                sequence[n++] = static_cast<unsigned char>(((length - 1) >> 8) | 0x40);
                sequence[n++] = static_cast<unsigned char>((length - 1) & 0xff);
            } else {
                sequence[n++] = static_cast<unsigned char>(length - 1);
            }
        };
        if (zero || xzero) {
            if (index != first) zeros(index - first);
            sequence[n++] = val_op(count, 1);
            if (index != last) zeros(last - index);
        } else {
            const int value = val_value(op);
            if (index != first) sequence[n++] = val_op(value, static_cast<int>(index - first));
            sequence[n++] = val_op(count, 1);
            if (index != last) sequence[n++] = val_op(value, static_cast<int>(last - index));
        }
        // Step 3: put the new opcodes in place of the old one.
        const std::size_t old_length = xzero ? 2 : 1;
        const long delta = static_cast<long>(n) - static_cast<long>(old_length);
        if (delta > 0 && text.size() + static_cast<std::size_t>(delta) > sparse_max_bytes) return promote();
        // The new length is the old one + delta, as in Redis. That differs from a plain
        // replace only in a corrupted string whose last XZERO lacks its second byte:
        // Redis then keeps just the first n - 1 bytes of the new opcodes.
        const std::size_t new_size = static_cast<std::size_t>(static_cast<long>(text.size()) + delta);
        std::string tail = p + old_length < text.size() ? text.substr(p + old_length) : std::string();
        text.resize(p);
        text.append(reinterpret_cast<const char*>(sequence), static_cast<std::size_t>(n));
        text += tail;
        text.resize(new_size);
        end = text.size();
    }

    // Step 4: merge adjacent VAL opcodes with the same value, up to 5 opcodes from the
    // one before.
    p = previous != std::string::npos ? previous : header_size;
    int scan = 5;
    while (p < end && scan--) {
        const unsigned char current = bytes(text)[p];
        if (is_xzero(current)) { p += 2; continue; }
        if (is_zero(current)) { p++; continue; }
        if (p + 1 < end && is_val(bytes(text)[p + 1])) {
            const int v1 = val_value(current);
            const int v2 = val_value(bytes(text)[p + 1]);
            if (v1 == v2) {
                const int length = val_length(current) + val_length(bytes(text)[p + 1]);
                if (length <= 4) {
                    bytes(text)[p + 1] = val_op(v1, length);
                    text.erase(p, 1);
                    end--;
                    continue;// try to merge it with the next one too
                }
            }
        }
        p++;
    }
    cache_invalidate(text);
    return 1;
}

// Redis's hllAdd(): 1 if a register changed, 0 if not, -1 if corrupted.
inline int add(std::string& text, std::string_view element) {
    long index = 0;
    const int count = pattern_length(element, index);
    if (encoding(text) == dense) return dense_set(bytes(text) + header_size, index, count);
    if (encoding(text) == sparse) return sparse_set(text, index, count);
    return -1;
}

// max[i] = MAX(max[i], register i). False if a sparse string is corrupted.
inline bool merge(unsigned char* max, const std::string& text) {
    if (encoding(text) == dense) {
        unsigned char values[registers];
        dense_unpack(bytes(text) + header_size, values);
        for (int i = 0; i < registers; i++) max[i] = std::max(max[i], values[i]);
        return true;
    }
    return walk_sparse(text, [&](int first, int length, int value) {
        for (int i = 0; i < length; i++) {
            if (value > max[first + i]) max[first + i] = static_cast<unsigned char>(value);
        }
    });
}

inline double sigma(double x) {
    if (x == 1.) return INFINITY;
    double z_previous;
    double y = 1;
    double z = x;
    do {
        x *= x;
        z_previous = z;
        z += x * y;
        y += y;
    } while (z_previous != z);
    return z;
}

inline double tau(double x) {
    if (x == 0. || x == 1.) return 0.;
    double z_previous;
    double y = 1.0;
    double z = 1 - x;
    do {
        x = std::sqrt(x);
        z_previous = z;
        y *= 0.5;
        z -= std::pow(1 - x, 2.0) * y;
    } while (z_previous != z);
    return z / 3;
}

// The estimate from a register histogram (Ertl's improved estimator, as in Redis).
inline std::uint64_t estimate(const int* histogram) {
    const double m = registers;
    double z = m * tau((m - histogram[q + 1]) / m);
    for (int j = q; j >= 1; --j) {
        z += histogram[j];
        z *= 0.5;
    }
    z += m * sigma(histogram[0] / m);
    return static_cast<std::uint64_t>(std::llround(static_cast<long double>(0.721347520444481703680 * m * m / z)));
}

// The count of a valid string; `invalid` is set if a sparse one is corrupted.
inline std::uint64_t count(const std::string& text, bool& invalid) {
    int histogram[64] = {0};
    if (encoding(text) == dense) {
        unsigned char values[registers];
        dense_unpack(bytes(text) + header_size, values);
        for (int i = 0; i < registers; i++) histogram[values[i]]++;
    } else {
        invalid = !walk_sparse(text, [&](int, int length, int value) { histogram[value] += length; });
    }
    return estimate(histogram);
}

// The count of merged registers, one byte each (PFCOUNT with several keys).
inline std::uint64_t count_raw(const unsigned char* max) {
    int histogram[64] = {0};
    for (int i = 0; i < registers; i++) histogram[max[i]]++;
    return estimate(histogram);
}

}  // namespace storage::hll
