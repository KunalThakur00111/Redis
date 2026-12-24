#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace protocol {

    enum class ParseStatus {// enum class gives us named outcomes such as complete, incomplete, or invalid
        complete,
        incomplete,
        invalid
    };

    struct ParseResult {
        ParseStatus status = ParseStatus::incomplete;
        std::vector<std::string> arguments;// like {"set","name","kunal"}
        std::size_t consumed = 0;// how many bytes this request consumes,
        std::string error;// explanation when the request is invalid
    };

    /*
    Where parsing of an incomplete request stopped, so the next call continues there
    instead of starting the request again. Without it, a big command arriving in many
    pieces is re-parsed (and its arguments re-copied) after every piece: quadratic time.
    The server keeps one per client; it is reset when a request completes or is invalid.
    */
    struct ParseProgress {
        std::size_t argument_count = 0;// from the "*N" line; 0 while that line is not read yet
        std::size_t next = 0;// bytes of this request parsed so far, counted from its first byte
        std::vector<std::string> arguments;// the arguments finished so far
        /*
        A big argument (at least big_argument_size, like Redis's PROTO_MBULK_BIG_ARG) whose
        content is still arriving is collected here instead of in the caller's input:
        big_length is its length (0 when there is none), big_argument its content and
        then "\r\n" (big_length + 2 bytes when complete), and `next` is already past it.
        The server reads the rest of it straight into big_argument, which then becomes
        the argument itself: a 1 MB value is not copied out of the input buffer.
        */
        std::size_t big_length = 0;
        std::string big_argument;
    };

    constexpr std::size_t big_argument_size = 32 * 1024;

    // Largest request the parser accepts, as in Redis (proto-max-bulk-len and the
    // multibulk limit for a client).
    constexpr std::size_t max_arguments = 1024 * 1024;
    constexpr std::size_t max_bulk_length = 512 * 1024 * 1024;

    ParseResult parse_request(const std::string& input, std::size_t start = 0);

    // Same, but continues from `progress`. The request must start at `start` in every
    // call: the caller may erase bytes before it, then pass the new start.
    ParseResult parse_request(const std::string& input, std::size_t start, ParseProgress& progress);

}