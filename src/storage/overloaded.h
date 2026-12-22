#pragma once

namespace storage {

/*
Lets std::visit take one lambda per type of a std::variant:

    std::visit(storage::overloaded{
        [&](const std::string& value) { ... },
        [&](const std::deque<std::string>& list) { ... },
        ...
    }, entry.value);

If the variant can hold a type that no lambda accepts, the program does not compile.
That is the point: when a new type is added to Entry::value, every place that saves
or loads values stops compiling until it handles the new type, so none is forgotten.
(Use exact parameter types, never "const auto&", or that check is lost.)
*/
template<class... Lambdas>
struct overloaded : Lambdas... {
    using Lambdas::operator()...;
};

}  // namespace storage
