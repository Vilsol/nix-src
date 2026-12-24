#pragma once
///@file

#include "nix/expr/nixexpr.hh"
#include "nix/expr/eval.hh"

#include <string>
#include <map>
#include <nlohmann/json_fwd.hpp>

namespace nix {

nlohmann::json printValueAsJSON(
    EvalState & state, bool strict, Value & v, const PosIdx pos, NixStringContext & context, bool copyToStore = true);

/**
 * Append the same text to `out` as `printValueAsJSON(...).dump()` returns,
 * without building the JSON tree.
 *
 * @return Whether all strings are valid UTF-8. If not, `dump()` throws an
 * error, and what was appended is of no use.
 */
[[nodiscard]] bool printValueAsJSON(
    EvalState & state,
    bool strict,
    Value & v,
    const PosIdx pos,
    std::string & out,
    NixStringContext & context,
    bool copyToStore = true);

/**
 * Append `s` as a JSON string.
 *
 * @return Whether `s` is valid UTF-8, as above.
 */
[[nodiscard]] bool printJSONString(std::string & out, std::string_view s);

void printValueAsJSON(
    EvalState & state,
    bool strict,
    Value & v,
    const PosIdx pos,
    std::ostream & str,
    NixStringContext & context,
    bool copyToStore = true);

MakeError(JSONSerializationError, Error);

} // namespace nix
