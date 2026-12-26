#pragma once
///@file

#include "nix/expr/eval.hh"
#include "nix/expr/nixexpr.hh"

#include <optional>
#include <string>

namespace nix {

/**
 * What the parser did, as far as that can't be derived from the resulting expression.
 */
struct ParserRecord
{
    /**
     * All symbols in the order in which they were looked up, with duplicates. The order in which symbols are created is
     * visible, e.g. it determines in which order the attributes of a set are forced.
     */
    std::vector<Symbol> symbols;

    /**
     * How the paths relative to the file are written.
     */
    boost::unordered_flat_map<const Expr *, std::string> paths;

    DocCommentMap docComments;

    /**
     * The file in the position table.
     */
    std::optional<PosTable::Origin> origin;

    /**
     * Whether the result depends on something other than the text and the location of the file.
     */
    bool impure = false;
};

/**
 * Convert the result of parsing a file and `Expr::bindVars()` to a string. Returns nothing if that
 * isn't possible.
 */
std::optional<std::string> encodeExpr(const Expr & expr, const ParserRecord & record, const SymbolTable & symbols);

/**
 * The reverse of `encodeExpr()`, for the file `path`. `data` has to be the result of `encodeExpr()`, and to exist as
 * long as `exprs`.
 */
Expr * decodeExpr(
    std::string_view data,
    const SourcePath & path,
    DocCommentMap & docComments,
    Exprs & exprs,
    SymbolTable & symbols,
    const StaticEnv & baseEnv,
    PosTable & positions);

/**
 * `decodeExpr()` returns placeholders for some parts of the expression, which are replaced when they are evaluated. If
 * `e` is one, returns the expression that it stands for. Only needed to find out the type of an expression.
 */
Expr & resolveLazyExpr(Expr & e);

} // namespace nix
