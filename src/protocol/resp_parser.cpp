#include "resp_parser.h"
#include <iostream>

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
                return invalid(progress, "Expected an array");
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
