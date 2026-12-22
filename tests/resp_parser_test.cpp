#include "../src/protocol/resp_parser.h"
#include <cassert>
#include <iostream>
#include <string>
#include <vector>

int main() {
    const std::string request =
        "*2\r\n$4\r\nECHO\r\n$5\r\nhello\r\n";

    auto complete = protocol::parse_request(request);

    assert(complete.status == protocol::ParseStatus::complete);
    assert(complete.arguments.size() == 2);
    assert(complete.arguments[0] == "ECHO");
    assert(complete.arguments[1] == "hello");
    assert(complete.consumed == request.size());

    // Every shorter prefix should require more bytes.
    for (std::size_t length = 0; length < request.size(); ++length) {
        auto partial = protocol::parse_request(request.substr(0, length));

        assert(partial.status == protocol::ParseStatus::incomplete);
        assert(partial.consumed == 0);
    }

    // Parse only the first request when two arrive together.
    auto pipelined = protocol::parse_request(request + request);

    assert(pipelined.status == protocol::ParseStatus::complete);
    assert(pipelined.arguments == complete.arguments);
    assert(pipelined.consumed == request.size());

    auto second = protocol::parse_request(request + request, request.size());
    assert(second.status == protocol::ParseStatus::complete);
    assert(second.arguments == complete.arguments);
    assert(second.consumed == request.size());

    auto missing_second = protocol::parse_request(request, request.size());
    assert(missing_second.status == protocol::ParseStatus::incomplete);

    // Content must be followed by CRLF.
    auto invalid = protocol::parse_request("*1\r\n$4\r\nPINGxx");

    assert(invalid.status == protocol::ParseStatus::invalid);
    assert(invalid.consumed == 0);

    // Resuming: feeding a request one byte at a time with a ParseProgress gives the same
    // result, and the progress is reset afterwards for the next request.
    {
        const std::string two = request + "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$0\r\n\r\n";
        protocol::ParseProgress progress;
        std::string buffer;
        std::size_t start = 0;
        std::vector<protocol::ParseResult> done;
        for (char ch : two) {
            buffer.push_back(ch);
            auto result = protocol::parse_request(buffer, start, progress);
            assert(result.status != protocol::ParseStatus::invalid);
            if (result.status == protocol::ParseStatus::complete) {
                start += result.consumed;
                done.push_back(result);
            }
        }
        assert(done.size() == 2);
        assert(done[0].arguments == complete.arguments);
        assert(done[0].consumed == request.size());
        assert((done[1].arguments == std::vector<std::string>{"SET", "k", ""}));
        assert(start == two.size());
        assert(progress.argument_count == 0 && progress.arguments.empty());

        // The caller may erase finished bytes before the incomplete request in between.
        protocol::ParseProgress erased;
        std::string input = request + request.substr(0, 10);
        auto first = protocol::parse_request(input, 0, erased);
        assert(first.status == protocol::ParseStatus::complete);
        assert(protocol::parse_request(input, first.consumed, erased).status == protocol::ParseStatus::incomplete);
        input.erase(0, first.consumed);
        input += request.substr(10);
        auto rest = protocol::parse_request(input, 0, erased);
        assert(rest.status == protocol::ParseStatus::complete);
        assert(rest.arguments == complete.arguments && rest.consumed == request.size());
    }

    // Limits as in Redis: up to 512 MiB per value and 1048576 arguments.
    assert(protocol::parse_request("*1048576\r\n").status == protocol::ParseStatus::incomplete);
    assert(protocol::parse_request("*1048577\r\n").error == "Too many arguments");
    assert(protocol::parse_request("*1\r\n$536870912\r\n").status == protocol::ParseStatus::incomplete);
    assert(protocol::parse_request("*1\r\n$536870913\r\n").error == "Bulk string too large");
    const std::string over_old_limit(65537, 'x');
    auto big = protocol::parse_request("*1\r\n$65537\r\n" + over_old_limit + "\r\n");
    assert(big.status == protocol::ParseStatus::complete && big.arguments[0] == over_old_limit);

    // A bad length line is rejected without waiting for its "\r\n".
    assert(protocol::parse_request("*1\r\n$99999999999").error == "Bulk string too large");
    assert(protocol::parse_request("*2x").error == "Invalid array count");
    assert(protocol::parse_request("*1\r\n$4x").error == "invalid bulk length");

    std::cout << "Parser tests passed\n";
}