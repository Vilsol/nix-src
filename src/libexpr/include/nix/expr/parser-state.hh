#pragma once
///@file

#include <limits>
#include <memory>
#include <memory_resource>

#include "nix/expr/eval.hh"
#include "nix/expr/expr-encoding.hh"
#include "nix/expr/value.hh"
#include "nix/expr/static-string-data.hh"

namespace nix {

/**
 * @note Storing a C-style `char *` and `size_t` allows us to avoid
 * having to define the special members that using string_view here
 * would implicitly delete.
 */
struct StringToken
{
    const char * p;
    size_t l;
    bool hasIndentation;

    operator std::string_view() const
    {
        return {p, l};
    }
};

/**
 * A growing array for the semantic values of the parser. Bison copies these values for every rule that it applies and
 * drops them on errors, so they are trivially copyable: the elements belong to the `memory` that is passed in, and
 * only one of the copies may be appended to.
 */
template<typename T>
class ParserVector
{
    static_assert(std::is_trivially_destructible_v<T>);

    T * elems;
    uint32_t size_;
    uint32_t capacity;

public:
    ParserVector() = default;

    void push_back(std::pmr::memory_resource & memory, const T & elem)
    {
        if (size_ == capacity) [[unlikely]] {
            uint32_t newCapacity = capacity ? 2 * capacity : 4;
            auto newElems = static_cast<T *>(memory.allocate(newCapacity * sizeof(T), alignof(T)));
            std::uninitialized_copy_n(elems, size_, newElems);
            elems = newElems;
            capacity = newCapacity;
        }
        std::construct_at(elems + size_++, elem);
    }

    /**
     * Drop all but the first `n` elements.
     */
    void truncate(size_t n)
    {
        assert(n <= size_);
        size_ = n;
    }

    T * begin() const
    {
        return elems;
    }

    T * end() const
    {
        return elems + size_;
    }

    size_t size() const
    {
        return size_;
    }

    bool empty() const
    {
        return size_ == 0;
    }

    T & operator[](size_t i) const
    {
        return elems[i];
    }
};

struct ParserFormals
{
    ParserVector<Formal> formals;
    bool ellipsis;

    operator Formals() const
    {
        return {formals, ellipsis};
    }
};

struct ParserLocation
{
    int beginOffset;
    int endOffset;
};

/**
 * This represents a string-like parse that possibly has yet to be constructed.
 *
 * Examples:
 * "foo"
 * ${"foo" + "bar"}
 * "foo.bar"
 * "foo-${a}"
 *
 * Using this type allows us to avoid construction altogether in cases where what we actually need is the string
 * contents. For example in foo."bar.baz", there is no need to construct an AST node for "bar.baz", but we don't know
 * that until we bubble the value up during parsing and see that it's a node in an AttrPath.
 */
class ToBeStringyExpr
{
private:
    using Raw = std::variant<std::monostate, std::string_view, Expr *>;
    Raw raw;

public:
    ToBeStringyExpr() = default;

    ToBeStringyExpr(std::string_view v)
        : raw(v)
    {
    }

    ToBeStringyExpr(Expr * expr)
        : raw(expr)
    {
        assert(expr);
    }

    /**
     * Visits the expression and invokes an overloaded functor object @p f.
     * If the underlying Expr has a dynamic type of ExprString the overload taking std::string_view
     * is invoked.
     *
     * Used to consistently handle simple StringExpr ${"string"} as non-dynamic attributes.
     * @see https://github.com/NixOS/nix/issues/14642
     */
    template<class F>
    void visit(const F & f)
    {
        std::visit(
            overloaded{
                [&](std::string_view str) { f(str); },
                [&](Expr * expr) {
                    ExprString * str = dynamic_cast<ExprString *>(expr);
                    if (str)
                        f(str->v.string_view());
                    else
                        f(expr);
                },
                [](std::monostate) { unreachable(); }},
            raw);
    }

    /**
     * Get or create an Expr from either an existing Expr or from a string.
     * Delays the allocation or an AST node in case the parser only cares about string contents.
     */
    Expr * toExpr(Exprs & exprs)
    {
        return std::visit(
            overloaded{
                [&](std::string_view str) -> Expr * { return exprs.add<ExprString>(exprs.alloc, str); },
                [&](Expr * expr) { return expr; },
                [](std::monostate) -> Expr * { unreachable(); }},
            raw);
    }
};

/**
 * The value of a symbol in the grammar. `%type` says which member is in use.
 */
union SemanticValue
{
    Expr * expr;
    ExprAttrs * attrs;
    StringToken token;
    NixInt integer;
    NixFloat floating;
    ToBeStringyExpr stringy;
    Formal formal;
    ParserFormals formals;
    ParserVector<Expr *> exprs;
    ParserVector<AttrName> attrPath;
    ParserVector<std::pair<AttrName, PosIdx>> attrNames;
    ParserVector<std::pair<PosIdx, Expr *>> stringParts;
    ParserVector<std::pair<PosIdx, std::variant<Expr *, StringToken>>> indStringParts;

    SemanticValue()
        : expr(nullptr)
    {
    }
};

static_assert(std::is_trivially_copyable_v<SemanticValue>);

struct LexerState
{
    /**
     * Tracks the distance to the last doc comment, in terms of lexer tokens.
     *
     * The lexer sets this to 0 when reading a doc comment, and increments it
     * for every matched rule; see `lexer-helpers.cc`.
     * Whitespace and comment rules decrement the distance, so that they result
     * in a net 0 change in distance.
     */
    int docCommentDistance = std::numeric_limits<int>::max();

    /**
     * The location of the last doc comment.
     */
    ParserLocation lastDocCommentLoc;

    /**
     * The location before the current token, to recover from yyless(0).
     */
    ParserLocation stashedLoc;

    /**
     * @brief Maps some positions to a DocComment, where the comment is relevant to the location.
     */
    DocCommentMap & positionToDocComment;

    PosTable & positions;
    PosTable::Origin origin;

    PosIdx at(const ParserLocation & loc);
};

struct ParserState
{
    const LexerState & lexerState;
    Exprs & exprs;
    SymbolTable & symbols;
    PosTable & positions;
    Expr * result;
    SourcePath basePath;
    PosTable::Origin origin;
    const ref<SourceAccessor> rootFS;
    static constexpr Expr::AstSymbols s = StaticEvalSymbols::create().exprSymbols;
    const EvalSettings & settings;

    /**
     * Holds the elements of `ParserVector`s until everything is parsed.
     */
    std::pmr::monotonic_buffer_resource memory = {};

    /**
     * Filled in if it isn't null.
     */
    ParserRecord * record = nullptr;

    Symbol createSymbol(std::string_view name)
    {
        auto symbol = symbols.create(name);
        if (record)
            record->symbols.push_back(symbol);
        return symbol;
    }

    void dupAttr(std::span<const AttrName> attrPath, const PosIdx pos, const PosIdx prevPos);
    void dupAttr(Symbol attr, const PosIdx pos, const PosIdx prevPos);
    void addAttr(
        ExprAttrs * attrs,
        ParserVector<AttrName> attrPath,
        const ParserLocation & loc,
        Expr * e,
        const ParserLocation & exprLoc);
    void
    addAttr(ExprAttrs * attrs, ParserVector<AttrName> & attrPath, const Symbol & symbol, ExprAttrs::AttrDef && def);
    void validateFormals(const Formals & formals, PosIdx pos = noPos, Symbol arg = {});
    Expr * stripIndentation(const PosIdx pos, std::span<std::pair<PosIdx, std::variant<Expr *, StringToken>>> es);
    PosIdx at(const ParserLocation & loc);
};

inline void ParserState::dupAttr(std::span<const AttrName> attrPath, const PosIdx pos, const PosIdx prevPos)
{
    throw ParseError(
        {.msg = HintFmt(
             "attribute '%1%' already defined at %2%", showAttrSelectionPath(symbols, attrPath), positions[prevPos]),
         .pos = positions[pos]});
}

inline void ParserState::dupAttr(Symbol attr, const PosIdx pos, const PosIdx prevPos)
{
    throw ParseError(
        {.msg = HintFmt("attribute '%1%' already defined at %2%", symbols[attr], positions[prevPos]),
         .pos = positions[pos]});
}

inline void ParserState::addAttr(
    ExprAttrs * attrs,
    ParserVector<AttrName> attrPath,
    const ParserLocation & loc,
    Expr * e,
    const ParserLocation & exprLoc)
{
    AttrName * i;
    // All attrpaths have at least one attr
    assert(!attrPath.empty());
    auto pos = at(loc);
    // Checking attrPath validity.
    // ===========================
    for (i = attrPath.begin(); i + 1 < attrPath.end(); i++) {
        ExprAttrs * nested;
        if (i->symbol) {
            ExprAttrs::AttrDefs::iterator j = attrs->attrs->find(i->symbol);
            if (j != attrs->attrs->end()) {
                nested = dynamic_cast<ExprAttrs *>(j->second.e);
                if (!nested) {
                    attrPath.truncate(i + 1 - attrPath.begin());
                    dupAttr(attrPath, pos, j->second.pos);
                }
            } else {
                nested = exprs.add<ExprAttrs>();
                (*attrs->attrs)[i->symbol] = ExprAttrs::AttrDef(nested, pos);
            }
        } else {
            nested = exprs.add<ExprAttrs>();
            attrs->dynamicAttrs->push_back(ExprAttrs::DynamicAttrDef(i->expr, nested, pos));
        }
        attrs = nested;
    }
    // Expr insertion.
    // ==========================
    if (i->symbol) {
        addAttr(attrs, attrPath, i->symbol, ExprAttrs::AttrDef(e, pos));
    } else {
        attrs->dynamicAttrs->push_back(ExprAttrs::DynamicAttrDef(i->expr, e, pos));
    }

    auto it = lexerState.positionToDocComment.find(pos);
    if (it != lexerState.positionToDocComment.end()) {
        e->setDocComment(it->second);
        lexerState.positionToDocComment.emplace(at(exprLoc), it->second);
    }
}

/**
 * Precondition: attrPath is used for error messages and should already contain
 * symbol as its last element.
 */
inline void ParserState::addAttr(
    ExprAttrs * attrs, ParserVector<AttrName> & attrPath, const Symbol & symbol, ExprAttrs::AttrDef && def)
{
    ExprAttrs::AttrDefs::iterator j = attrs->attrs->find(symbol);
    if (j != attrs->attrs->end()) {
        // This attr path is already defined. However, if both
        // e and the expr pointed by the attr path are two attribute sets,
        // we want to merge them.
        // Otherwise, throw an error.
        auto ae = dynamic_cast<ExprAttrs *>(def.e);
        auto jAttrs = dynamic_cast<ExprAttrs *>(j->second.e);

        // N.B. In a world in which we are less bound by our past mistakes, we
        // would also test that jAttrs and ae are not recursive. The effect of
        // not doing so is that any `rec` marker on ae is discarded, and any
        // `rec` marker on jAttrs will apply to the attributes in ae.
        // See https://github.com/NixOS/nix/issues/9020.
        if (jAttrs && ae) {
            if (ae->inheritFromExprs && !jAttrs->inheritFromExprs)
                jAttrs->inheritFromExprs = std::make_unique<std::pmr::vector<Expr *>>();
            for (auto & ad : *ae->attrs) {
                if (ad.second.kind == ExprAttrs::AttrDef::Kind::InheritedFrom) {
                    auto & sel = dynamic_cast<ExprSelect &>(*ad.second.e);
                    auto & from = dynamic_cast<ExprInheritFrom &>(*sel.e);
                    from.displ += jAttrs->inheritFromExprs->size();
                }
                attrPath.push_back(memory, AttrName(ad.first));
                addAttr(jAttrs, attrPath, ad.first, std::move(ad.second));
                attrPath.truncate(attrPath.size() - 1);
            }
            ae->attrs->clear();
            jAttrs->dynamicAttrs->insert(
                jAttrs->dynamicAttrs->end(),
                std::make_move_iterator(ae->dynamicAttrs->begin()),
                std::make_move_iterator(ae->dynamicAttrs->end()));
            ae->dynamicAttrs->clear();
            if (ae->inheritFromExprs) {
                jAttrs->inheritFromExprs->insert(
                    jAttrs->inheritFromExprs->end(),
                    std::make_move_iterator(ae->inheritFromExprs->begin()),
                    std::make_move_iterator(ae->inheritFromExprs->end()));
                ae->inheritFromExprs = nullptr;
            }
        } else {
            dupAttr(attrPath, def.pos, j->second.pos);
        }
    } else {
        // This attr path is not defined. Let's create it.
        attrs->attrs->emplace(symbol, def);
        def.e->setName(symbol);
    }
}

inline void ParserState::validateFormals(const Formals & formals, PosIdx pos, Symbol arg)
{
    std::sort(formals.formals.begin(), formals.formals.end(), [](const auto & a, const auto & b) {
        return std::tie(a.name, a.pos) < std::tie(b.name, b.pos);
    });

    std::optional<std::pair<Symbol, PosIdx>> duplicate;
    for (size_t i = 0; i + 1 < formals.formals.size(); i++) {
        if (formals.formals[i].name != formals.formals[i + 1].name)
            continue;
        std::pair thisDup{formals.formals[i].name, formals.formals[i + 1].pos};
        duplicate = std::min(thisDup, duplicate.value_or(thisDup));
    }
    if (duplicate)
        throw ParseError(
            {.msg = HintFmt("duplicate formal function argument '%1%'", symbols[duplicate->first]),
             .pos = positions[duplicate->second]});

    if (arg && formals.has(arg))
        throw ParseError(
            {.msg = HintFmt("duplicate formal function argument '%1%'", symbols[arg]), .pos = positions[pos]});
}

inline Expr *
ParserState::stripIndentation(const PosIdx pos, std::span<std::pair<PosIdx, std::variant<Expr *, StringToken>>> es)
{
    if (es.empty())
        return exprs.add<ExprString>(""_sds);

    /* Figure out the minimum indentation.  Note that by design
       whitespace-only final lines are not taken into account.  (So
       the " " in "\n ''" is ignored, but the " " in "\n foo''" is.) */
    bool atStartOfLine = true; /* = seen only whitespace in the current line */
    size_t minIndent = 1000000;
    size_t curIndent = 0;
    for (auto & [i_pos, i] : es) {
        auto * str = std::get_if<StringToken>(&i);
        if (!str || !str->hasIndentation) {
            /* Anti-quotations and escaped characters end the current start-of-line whitespace. */
            if (atStartOfLine) {
                atStartOfLine = false;
                if (curIndent < minIndent)
                    minIndent = curIndent;
            }
            continue;
        }
        for (size_t j = 0; j < str->l; ++j) {
            if (atStartOfLine) {
                if (str->p[j] == ' ')
                    curIndent++;
                else if (str->p[j] == '\n') {
                    /* Empty line, doesn't influence minimum
                       indentation. */
                    curIndent = 0;
                } else {
                    atStartOfLine = false;
                    if (curIndent < minIndent)
                        minIndent = curIndent;
                }
            } else {
                j = std::string_view(*str).find('\n', j);
                if (j == std::string_view::npos)
                    break;
                atStartOfLine = true;
                curIndent = 0;
            }
        }
    }

    /* Strip spaces from each line. */
    std::vector<std::pair<PosIdx, Expr *>> es2{};
    atStartOfLine = true;
    size_t curDropped = 0;
    size_t n = es.size();
    auto i = es.begin();
    const auto trimExpr = [&](Expr * e) {
        atStartOfLine = false;
        curDropped = 0;
        es2.emplace_back(i->first, e);
    };
    const auto trimString = [&](const StringToken & t) {
        std::string s2;
        s2.reserve(t.l);
        for (size_t j = 0; j < t.l; ++j) {
            if (atStartOfLine) {
                if (t.p[j] == ' ') {
                    if (curDropped++ >= minIndent)
                        s2 += t.p[j];
                } else if (t.p[j] == '\n') {
                    curDropped = 0;
                    s2 += t.p[j];
                } else {
                    atStartOfLine = false;
                    curDropped = 0;
                    s2 += t.p[j];
                }
            } else {
                auto end = std::string_view(t).find('\n', j);
                atStartOfLine = end != std::string_view::npos;
                if (!atStartOfLine)
                    end = t.l - 1;
                s2.append(t.p + j, end + 1 - j);
                j = end;
            }
        }

        /* Remove the last line if it is empty and consists only of
           spaces. */
        if (n == 1) {
            std::string::size_type p = s2.find_last_of('\n');
            if (p != std::string::npos && s2.find_first_not_of(' ', p + 1) == std::string::npos)
                s2 = std::string(s2, 0, p + 1);
        }

        // Ignore empty strings for a minor optimisation and AST simplification
        if (s2 != "") {
            es2.emplace_back(i->first, exprs.add<ExprString>(exprs.alloc, s2));
        }
    };
    for (; i != es.end(); ++i, --n) {
        std::visit(overloaded{trimExpr, trimString}, i->second);
    }

    // If there is nothing at all, return the empty string directly.
    // This also ensures that equivalent empty strings result in the same ast, which is helpful when testing formatters.
    if (es2.size() == 0) {
        auto * const result = exprs.add<ExprString>(""_sds);
        return result;
    }

    /* If this is a single string, then don't do a concatenation. */
    if (es2.size() == 1 && dynamic_cast<ExprString *>((es2)[0].second)) {
        auto * const result = (es2)[0].second;
        return result;
    }
    return exprs.add<ExprConcatStrings>(exprs.alloc, pos, true, es2);
}

inline PosIdx LexerState::at(const ParserLocation & loc)
{
    return positions.add(origin, loc.beginOffset);
}

inline PosIdx ParserState::at(const ParserLocation & loc)
{
    return positions.add(origin, loc.beginOffset);
}

} // namespace nix
