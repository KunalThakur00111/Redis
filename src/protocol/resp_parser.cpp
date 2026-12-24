#include "resp_parser.h"
#include <algorithm>
#include <iostream>
#include <string_view>

namespace protocol{
namespace {

    enum class NumberProblem { missing, not_digit, too_large };

    /*
    Reads the digits of a "*N\r\n" or "$N\r\n" line, starting just after the '*' or '$'.
    Returns complete (value set, line_end = position of "\r\n"), incomplete (more bytes
    needed) or invalid (problem set). Each byte is checked as soon as it arrives, so a
    bad line is rejected at once instead of waiting for a "\r\n" that may never come,
    and the scan stops after a few digits (too_large) however much input follows.
    */
    ParseStatus read_number(const std::string& input, std::size_t from, std::size_t max,
                            std::size_t& value, std::size_t& line_end, NumberProblem& problem){
        value = 0;
        for(std::size_t i = from; i < input.size(); i++){
            char ch = input[i];
            if(ch == '\r'){
                if(i == from){
                    problem = NumberProblem::missing;
                    return ParseStatus::invalid;
                }
                if(i + 1 == input.size()) return ParseStatus::incomplete;
                if(input[i + 1] != '\n'){
                    problem = NumberProblem::not_digit;
                    return ParseStatus::invalid;
                }
                line_end = i;
                return ParseStatus::complete;
            }
            if(ch < '0' || ch > '9'){
                problem = NumberProblem::not_digit;
                return ParseStatus::invalid;
            }
            std::size_t digit = static_cast<std::size_t>(ch - '0');
            if(value > (max - digit) / 10){
                problem = NumberProblem::too_large;
                return ParseStatus::invalid;
            }
            value = value * 10 + digit;
        }
        return ParseStatus::incomplete;
    }

    ParseResult invalid(ParseProgress& progress, const char* error){
        progress = ParseProgress{};
        ParseResult result;
        result.status = ParseStatus::invalid;
        result.error = error;
        return result;
    }

    int hex_digit(char ch){
        if(ch >= '0' && ch <= '9') return ch - '0';
        if(ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if(ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    }

    bool is_space(char ch){
        return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
    }

    /*
    Splits one inline line into arguments, with the same rules as Redis's sdssplitargs():
    words are separated by spaces; "double quotes" allow \n \r \t \b \a \xHH and \
    followed by any other character (that character); 'single quotes' allow only \'.
    A closing quote must be followed by a space or the end of the line. Returns false
    for unbalanced quotes.
    */
    bool split_inline(std::string_view line, std::vector<std::string>& arguments){
        std::size_t i = 0;
        while(true){
            while(i < line.size() && is_space(line[i])) i++;
            if(i == line.size()) return true;
            std::string current;
            bool in_double = false, in_single = false, done = false;
            while(!done){
                if(in_double){
                    if(i == line.size()) return false;
                    const char ch = line[i];
                    if(ch == '\\' && i + 3 < line.size() && line[i + 1] == 'x' &&
                       hex_digit(line[i + 2]) >= 0 && hex_digit(line[i + 3]) >= 0){
                        current += static_cast<char>(hex_digit(line[i + 2]) * 16 + hex_digit(line[i + 3]));
                        i += 3;
                    } else if(ch == '\\' && i + 1 < line.size()){
                        i++;
                        switch(line[i]){
                            case 'n': current += '\n'; break;
                            case 'r': current += '\r'; break;
                            case 't': current += '\t'; break;
                            case 'b': current += '\b'; break;
                            case 'a': current += '\a'; break;
                            default: current += line[i]; break;
                        }
                    } else if(ch == '"'){
                        if(i + 1 < line.size() && !is_space(line[i + 1])) return false;
                        done = true;
                    } else {
                        current += ch;
                    }
                } else if(in_single){
                    if(i == line.size()) return false;
                    const char ch = line[i];
                    if(ch == '\\' && i + 1 < line.size() && line[i + 1] == '\''){
                        i++;
                        current += '\'';
                    } else if(ch == '\''){
                        if(i + 1 < line.size() && !is_space(line[i + 1])) return false;
                        done = true;
                    } else {
                        current += ch;
                    }
                } else {
                    if(i == line.size()) break;
                    const char ch = line[i];
                    if(is_space(ch)) done = true;
                    else if(ch == '"') in_double = true;
                    else if(ch == '\'') in_single = true;
                    else current += ch;
                }
                if(i < line.size()) i++;
            }
            arguments.push_back(std::move(current));
        }
    }

    /*
    An inline command: one line of words, as typed in telnet or sent by redis-benchmark's
    PING_INLINE ("PING\r\n"). Like Redis, an empty line runs nothing: it is returned as
    a complete request with no arguments, which the server skips. A line longer than
    max_inline_size without a newline is an error.
    */
    constexpr std::size_t max_inline_size = 64 * 1024;

    ParseResult parse_inline(const std::string& input, std::size_t start, ParseProgress& progress){
        ParseResult result;
        const std::size_t newline = input.find('\n', start);
        if(newline == std::string::npos){
            if(input.size() - start > max_inline_size){
                return invalid(progress, "too big inline request");
            }
            return result;// incomplete
        }
        std::size_t end = newline;
        if(end > start && input[end - 1] == '\r') end--;
        std::vector<std::string> arguments;
        if(!split_inline(std::string_view(input).substr(start, end - start), arguments)){
            return invalid(progress, "unbalanced quotes in request");
        }
        result.status = ParseStatus::complete;
        result.arguments = std::move(arguments);// empty for an empty line
        result.consumed = newline + 1 - start;
        return result;
    }

}

    ParseResult parse_request(const std::string& input, std::size_t start){
        ParseProgress progress;
        return parse_request(input, start, progress);
    }

    ParseResult parse_request(const std::string& input, std::size_t start, ParseProgress& progress){
        ParseResult result;
        if(start >= input.size()){
            return result;
        }

        if(progress.argument_count == 0){// the "*N" line
            if(input[start]!='*'){
                return parse_inline(input, start, progress);
            }
            std::size_t argument_count = 0;
            std::size_t line_end = 0;
            NumberProblem problem{};
            ParseStatus status = read_number(input, start + 1, max_arguments, argument_count, line_end, problem);
            if(status == ParseStatus::incomplete) return result;
            if(status == ParseStatus::invalid){
                return invalid(progress, problem == NumberProblem::missing ? "Missing array count" :
                                         problem == NumberProblem::not_digit ? "Invalid array count" :
                                                                               "Too many arguments");
            }
            if(argument_count==0){
                return invalid(progress, "Command array must not be empty");
            }
            progress.argument_count = argument_count;
            progress.next = line_end + 2 - start;
        }

        while(progress.arguments.size() < progress.argument_count){
            if(progress.big_length > 0){// see ParseProgress::big_argument
                std::string& big = progress.big_argument;
                if(big.size() < progress.big_length + 2) return result;// still arriving
                if(big[progress.big_length] != '\r' || big[progress.big_length + 1] != '\n'){
                    return invalid(progress, "Expected CRLF after bulk string content");
                }
                big.resize(progress.big_length);
                progress.arguments.push_back(std::move(big));
                big = std::string();
                progress.big_length = 0;
                continue;
            }
            std::size_t position = start + progress.next;
            if (position >= input.size()) {
                return result;  // Need more bytes.
            }

            if (input[position] != '$') {
                return invalid(progress, "Expected a bulk string");
            }

            std::size_t bulk_length = 0;
            std::size_t length_end = 0;
            NumberProblem problem{};
            ParseStatus status = read_number(input, position + 1, max_bulk_length, bulk_length, length_end, problem);
            if(status == ParseStatus::incomplete) return result;
            if(status == ParseStatus::invalid){
                return invalid(progress, problem == NumberProblem::missing ? "Missing bulk string length" :
                                         problem == NumberProblem::not_digit ? "invalid bulk length" :
                                                                               "Bulk string too large");
            }

            std::size_t content_start = length_end + 2;

            // Next step: read bulk_length bytes and verify their terminator.
            std::size_t available = input.size() - content_start;

            if (bulk_length > available) {
                if (bulk_length >= big_argument_size) {
                    // Collect it outside `input` (see ParseProgress::big_argument). What
                    // arrived so far is all content, up to the end of input.
                    progress.big_length = bulk_length;
                    // At most 64 MiB ahead: a client cannot make the server set aside
                    // 512 MiB just by announcing it; beyond that it grows as it arrives.
                    progress.big_argument.reserve(std::min<std::size_t>(bulk_length + 2, 64 * 1024 * 1024));
                    progress.big_argument.assign(input, content_start, std::string::npos);
                    progress.next = input.size() - start;
                }
                return result;  // Content is incomplete.
            }

            if (available - bulk_length < 2) {
                return result;  // Need the two terminator bytes.
            }

            std::size_t content_end = content_start + bulk_length;

            if (input[content_end] != '\r' ||
                input[content_end + 1] != '\n') {
                return invalid(progress, "Expected CRLF after bulk string content");
            }

            // Copied once: the next call starts after this argument.
            progress.arguments.push_back(
                input.substr(content_start, bulk_length)
            );
            progress.next = content_end + 2 - start;
            //return result;  // Temporary: content parsing is not implemented yet.
        }
        result.status=ParseStatus::complete;
        result.arguments=std::move(progress.arguments);
        result.consumed=progress.next;
        progress = ParseProgress{};
        return result;
    }
}
