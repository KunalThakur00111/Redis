#pragma once

#include <string_view>

namespace commands {

/*
Redis's glob-style matching (stringmatchlen() in Redis's util.c), used by KEYS and
SCAN MATCH:
    *       any run of characters, also none        h*llo  -> hllo, heeeello
    ?       exactly one character                    h?llo  -> hello, hallo
    [abc]   one of these characters                  h[ae]llo -> hello, hallo
    [^e]    any character except these               h[^e]llo -> hallo, not hello
    [a-c]   a range (also written backwards, [c-a])  h[a-b]llo -> hallo, hbllo
    \\x      the character x itself (\\* matches a literal *)
It is a port of Redis's code, so odd patterns (an unclosed '[', a trailing '\\')
behave exactly as in Redis.
*/
bool glob_match(std::string_view pattern, std::string_view text);

}  // namespace commands
