#pragma once

#include <cstddef>

#include "parser-scanner-decls.hh"

namespace nix::lexer::internal {

void initLoc(Parser::location_type * loc);

/**
 * Record that the token at `loc` comes directly after a doc comment.
 */
void addDocComment(LexerState & lexerState, const Parser::location_type & loc);

/* Called for every token. */
inline void adjustLoc(LexerState & lexerState, Parser::location_type * loc, size_t len)
{
    lexerState.stashedLoc = *loc;

    if (lexerState.docCommentDistance == 1) [[unlikely]]
        addDocComment(lexerState, *loc);
    lexerState.docCommentDistance++;

    loc->beginOffset = loc->endOffset;
    loc->endOffset += len;
}

/**
 * Puts the lexer in REPL bindings mode before the first token. This causes
 * the parser to accept REPL bindings (attribute definitions).
 */
void setReplBindingsMode(yyscan_t scanner);

} // namespace nix::lexer::internal
