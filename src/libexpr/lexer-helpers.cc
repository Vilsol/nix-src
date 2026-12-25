#include "lexer-helpers.hh"

void nix::lexer::internal::initLoc(Parser::location_type * loc)
{
    loc->beginOffset = loc->endOffset = 0;
}

void nix::lexer::internal::addDocComment(LexerState & lexerState, const Parser::location_type & loc)
{
    ParserLocation doc;
    doc.beginOffset = lexerState.lastDocCommentLoc.beginOffset;
    ParserLocation docEnd;
    docEnd.beginOffset = lexerState.lastDocCommentLoc.endOffset;
    DocComment docComment{lexerState.at(doc), lexerState.at(docEnd)};
    PosIdx locPos = lexerState.at(loc);
    lexerState.positionToDocComment.emplace(locPos, docComment);
}
