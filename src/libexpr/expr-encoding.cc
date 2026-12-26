#include "nix/expr/expr-encoding.hh"

#include <boost/container/small_vector.hpp>

#include <bit>
#include <typeinfo>

namespace nix {

namespace {

enum struct Tag : uint8_t {
    Var,
    BaseVar,
    WithVar,
    Int,
    Float,
    String,
    Path,
    Select,
    SelectOr,
    HasAttr,
    Attrs,
    RecAttrs,
    List,
    Lambda,
    Call,
    Let,
    With,
    If,
    Assert,
    Not,
    Eq,
    NEq,
    And,
    Or,
    Impl,
    ConcatLists,
    Update,
    ConcatStrings,
    Add,
    Pos,
    Lazy,
};

using AttrDef = ExprAttrs::AttrDef;

/**
 * Whether `Expr::maybeThunk()` returns the value right away.
 */
constexpr bool isImmediate(Tag tag)
{
    return tag <= Tag::Path || tag == Tag::Lambda;
}

/* What is known about a lambda. */
constexpr uint8_t lambdaName = 1, lambdaArg = 2, lambdaFormals = 4, lambdaEllipsis = 8, lambdaDoc = 16;

/**
 * Encoded expressions of at least this size are only decoded when they're needed, if that may never happen.
 */
constexpr size_t minLazySize = 32;

/**
 * Thrown for expressions that can't be encoded.
 */
struct NotEncodable
{};

class Encoder
{
    std::string out;
    const ParserRecord & record;
    const PosTable::Origin & origin;

    boost::unordered_flat_map<Symbol, uint32_t, std::hash<Symbol>> symbolNumbers;
    std::vector<Symbol> symbols;
    boost::unordered_flat_map<Displacement, uint32_t> baseVarNumbers;
    std::vector<Symbol> baseVars;

    uint32_t lastPos = 0;

    /**
     * The number of environments between the current expression and the base environment.
     */
    Level depth = 0;

    typedef void (Encoder::*Method)(const Expr &);
    static const boost::unordered_flat_map<const std::type_info *, Method> methods;

public:
    Encoder(const ParserRecord & record)
        : record(record)
        , origin(*record.origin)
    {
        for (auto symbol : record.symbols)
            symbolNumber(symbol);
    }

    std::string run(const Expr & expr, const SymbolTable & symbolTable)
    {
        encode(expr);
        auto body = std::move(out);

        std::vector<uint32_t> baseVarSymbols;
        for (auto name : baseVars)
            baseVarSymbols.push_back(symbolNumber(name));

        out.clear();
        number(origin.size);
        byte(record.paths.empty() ? 0 : 1);

        number(symbols.size());
        for (auto symbol : symbols)
            string(symbolTable[symbol]);

        number(baseVarSymbols.size());
        for (auto n : baseVarSymbols)
            number(n);

        lastPos = 0;
        std::vector<std::pair<PosIdx, DocComment>> docs(record.docComments.begin(), record.docComments.end());
        std::ranges::sort(docs, {}, &std::pair<PosIdx, DocComment>::first);
        number(docs.size());
        for (auto & [pos, doc] : docs) {
            position(pos);
            position(doc.begin);
            position(doc.end);
        }

        return out + body;
    }

private:
    void byte(uint8_t n)
    {
        out.push_back(n);
    }

    void tag(Tag t)
    {
        byte((uint8_t) t);
    }

    void number(uint64_t n)
    {
        char buf[10];
        size_t size = 0;
        while (n >= 0x80) {
            buf[size++] = n | 0x80;
            n >>= 7;
        }
        buf[size++] = n;
        out.append(buf, size);
    }

    void word(uint64_t n)
    {
        out.append((const char *) &n, sizeof(n));
    }

    void string(std::string_view s)
    {
        number(s.size());
        out.append(s);
    }

    /* Besides those in the record there are predefined symbols that the parser uses without looking them up. */
    uint32_t symbolNumber(Symbol symbol)
    {
        auto [i, isNew] = symbolNumbers.try_emplace(symbol, symbols.size());
        if (isNew)
            symbols.push_back(symbol);
        return i->second;
    }

    void symbol(Symbol symbol)
    {
        number(symbolNumber(symbol));
    }

    /* The difference to the previous position, since that is usually small. */
    void position(PosIdx pos)
    {
        uint32_t n = pos ? origin.offsetOf(pos) + 1 : 0;
        if (n > origin.size + 1)
            throw NotEncodable();
        auto diff = (int32_t) (n - lastPos);
        number(((uint32_t) diff << 1) ^ (uint32_t) (diff >> 31));
        lastPos = n;
    }

    void attrPath(std::span<const AttrName> path)
    {
        number(path.size());
        for (auto & i : path)
            if (i.symbol)
                number(symbolNumber(i.symbol) + 1);
            else {
                number(0);
                encode(*i.expr);
            }
    }

    /* Our thread has a smaller stack than the evaluator. */
    static constexpr size_t maxNesting = 1000;
    size_t nesting = 0;

    void encode(const Expr & e)
    {
        auto i = methods.find(&typeid(e));
        if (i == methods.end() || nesting == maxNesting)
            throw NotEncodable();
        nesting++;
        (this->*i->second)(e);
        nesting--;
    }

    /**
     * For expressions that are only evaluated under some circumstances.
     */
    void encodeLazy(const Expr & e)
    {
        auto start = out.size();
        auto pos = lastPos;
        encode(e);
        auto size = out.size() - start;
        if (size < minLazySize || isImmediate((Tag) out[start]))
            return;
        std::string rest(out, start);
        out.resize(start);
        tag(Tag::Lazy);
        number(size);
        out += rest;
        /* So that what comes next can be decoded without this. */
        lastPos = pos;
    }

    void encodeVar(const Expr & expr)
    {
        auto & e = static_cast<const ExprVar &>(expr);
        binding(e);
        symbol(e.name);
        position(e.pos);
    }

    /**
     * Where the variable is at runtime.
     */
    void binding(const ExprVar & e)
    {
        if (e.fromWith)
            tag(Tag::WithVar);
        else if (e.level == depth) {
            tag(Tag::BaseVar);
            auto [i, isNew] = baseVarNumbers.try_emplace(e.displ, baseVars.size());
            if (isNew)
                baseVars.push_back(e.name);
            number(i->second);
        } else {
            tag(Tag::Var);
            number(e.level);
            number(e.displ);
        }
    }

    void encodeInt(const Expr & e)
    {
        tag(Tag::Int);
        word(static_cast<const ExprInt &>(e).v.integer().value);
    }

    void encodeFloat(const Expr & e)
    {
        tag(Tag::Float);
        word(std::bit_cast<uint64_t>(static_cast<const ExprFloat &>(e).v.fpoint()));
    }

    void encodeString(const Expr & e)
    {
        tag(Tag::String);
        string(static_cast<const ExprString &>(e).v.string_view());
    }

    void encodePath(const Expr & e)
    {
        auto i = record.paths.find(&e);
        if (i == record.paths.end())
            throw NotEncodable();
        tag(Tag::Path);
        string(i->second);
    }

    void encodeSelect(const Expr & expr)
    {
        auto & e = static_cast<const ExprSelect &>(expr);
        tag(e.def ? Tag::SelectOr : Tag::Select);
        position(e.pos);
        encode(*e.e);
        attrPath(e.getAttrPath());
        if (e.def)
            encodeLazy(*e.def);
    }

    void encodeHasAttr(const Expr & expr)
    {
        auto & e = static_cast<const ExprOpHasAttr &>(expr);
        tag(Tag::HasAttr);
        encode(*e.e);
        attrPath(e.attrPath);
    }

    void encodeAttrs(const Expr & expr)
    {
        auto & e = static_cast<const ExprAttrs &>(expr);
        tag(e.recursive ? Tag::RecAttrs : Tag::Attrs);
        attrs(e, e.recursive);
        if (e.recursive)
            depth--;
    }

    /**
     * If `ownEnv`, the attributes have an environment, and `depth` is that of the environment afterwards.
     */
    void attrs(const ExprAttrs & e, bool ownEnv)
    {
        position(e.pos);

        number(e.defs.size());
        for (auto & def : e.defs) {
            symbol(def.name);
            byte((uint8_t) def.kind);
        }

        /* Inherited attributes are evaluated outside of the environment. */
        for (auto & def : e.defs)
            if (def.kind == AttrDef::Kind::Inherited) {
                auto var = dynamic_cast<const ExprVar *>(def.e);
                if (!var || var->name != def.name || var->pos != def.pos)
                    throw NotEncodable();
                position(def.pos);
                binding(*var);
            }

        if (ownEnv)
            depth++;

        number(e.inheritFromExprs ? e.inheritFromExprs->size() + 1 : 0);
        if (e.inheritFromExprs)
            for (auto from : *e.inheritFromExprs)
                encode(*from);

        /* All attributes of an `inherit` share an `ExprInheritFrom`. */
        boost::container::small_vector<const Expr *, 4> froms;

        for (auto & def : e.defs) {
            if (def.kind == AttrDef::Kind::Inherited)
                continue;
            position(def.pos);
            if (def.kind == AttrDef::Kind::Plain) {
                encodeLazy(*def.e);
                continue;
            }
            auto select = dynamic_cast<const ExprSelect *>(def.e);
            auto from = select ? dynamic_cast<const ExprInheritFrom *>(select->e) : nullptr;
            if (!from || select->def || select->nAttrPath != 1 || select->attrPathStart->symbol != def.name
                || select->pos != def.pos)
                throw NotEncodable();
            size_t i = std::ranges::find(froms, from) - froms.begin();
            number(i);
            if (i == froms.size()) {
                froms.push_back(from);
                position(from->pos);
                number(from->displ);
            }
        }

        number(e.dynamicAttrs->size());
        for (auto & i : *e.dynamicAttrs) {
            position(i.pos);
            encode(*i.nameExpr);
            encodeLazy(*i.valueExpr);
        }
    }

    void encodeList(const Expr & expr)
    {
        auto & e = static_cast<const ExprList &>(expr);
        tag(Tag::List);
        number(e.elems.size());
        for (auto elem : e.elems)
            encodeLazy(*elem);
    }

    void encodeLambda(const Expr & expr)
    {
        auto & e = static_cast<const ExprLambda &>(expr);
        auto formals = e.getFormals();
        tag(Tag::Lambda);
        byte(
            (e.name ? lambdaName : 0) | (e.arg ? lambdaArg : 0) | (formals ? lambdaFormals : 0)
            | (formals && formals->ellipsis ? lambdaEllipsis : 0) | (e.docComment ? lambdaDoc : 0));
        position(e.pos);
        if (e.name)
            symbol(e.name);
        if (e.arg)
            symbol(e.arg);
        if (e.docComment) {
            position(e.docComment.begin);
            position(e.docComment.end);
        }
        depth++;
        if (formals) {
            number(formals->formals.size());
            for (auto & i : formals->formals) {
                symbol(i.name);
                position(i.pos);
                byte(i.def ? 1 : 0);
            }
            for (auto & i : formals->formals)
                if (i.def)
                    encodeLazy(*i.def);
        }
        encodeLazy(*e.body);
        depth--;
    }

    void encodeCall(const Expr & expr)
    {
        auto & e = static_cast<const ExprCall &>(expr);
        /* The parser may have printed a warning. */
        if (e.cursedOrEndPos)
            throw NotEncodable();
        tag(Tag::Call);
        position(e.pos);
        encode(*e.fun);
        number(e.args->size());
        for (auto arg : *e.args)
            encodeLazy(*arg);
    }

    void encodeLet(const Expr & expr)
    {
        auto & e = static_cast<const ExprLet &>(expr);
        if (e.attrs->recursive)
            throw NotEncodable();
        tag(Tag::Let);
        attrs(*e.attrs, true);
        encode(*e.body);
        depth--;
    }

    void encodeWith(const Expr & expr)
    {
        auto & e = static_cast<const ExprWith &>(expr);
        tag(Tag::With);
        position(e.pos);
        encode(*e.attrs);
        depth++;
        encode(*e.body);
        depth--;
    }

    void encodeIf(const Expr & expr)
    {
        auto & e = static_cast<const ExprIf &>(expr);
        tag(Tag::If);
        position(e.pos);
        encode(*e.cond);
        encodeLazy(*e.then);
        encodeLazy(*e.else_);
    }

    void encodeAssert(const Expr & expr)
    {
        auto & e = static_cast<const ExprAssert &>(expr);
        tag(Tag::Assert);
        position(e.pos);
        encode(*e.cond);
        encode(*e.body);
    }

    void encodeNot(const Expr & expr)
    {
        tag(Tag::Not);
        encode(*static_cast<const ExprOpNot &>(expr).e);
    }

    template<typename T, Tag t>
    void encodeBinOp(const Expr & expr)
    {
        auto & e = static_cast<const T &>(expr);
        tag(t);
        position(e.pos);
        encode(*e.e1);
        encode(*e.e2);
    }

    void encodeConcatStrings(const Expr & expr)
    {
        auto & e = static_cast<const ExprConcatStrings &>(expr);
        tag(e.forceString ? Tag::ConcatStrings : Tag::Add);
        position(e.pos);
        number(e.es.size());
        for (auto & [pos, e] : e.es) {
            position(pos);
            encode(*e);
        }
    }

    void encodePos(const Expr & e)
    {
        tag(Tag::Pos);
        position(static_cast<const ExprPos &>(e).pos);
    }
};

const boost::unordered_flat_map<const std::type_info *, Encoder::Method> Encoder::methods = {
    {&typeid(ExprVar), &Encoder::encodeVar},
    {&typeid(ExprInt), &Encoder::encodeInt},
    {&typeid(ExprFloat), &Encoder::encodeFloat},
    {&typeid(ExprString), &Encoder::encodeString},
    {&typeid(ExprPath), &Encoder::encodePath},
    {&typeid(ExprSelect), &Encoder::encodeSelect},
    {&typeid(ExprOpHasAttr), &Encoder::encodeHasAttr},
    {&typeid(ExprAttrs), &Encoder::encodeAttrs},
    {&typeid(ExprList), &Encoder::encodeList},
    {&typeid(ExprLambda), &Encoder::encodeLambda},
    {&typeid(ExprCall), &Encoder::encodeCall},
    {&typeid(ExprLet), &Encoder::encodeLet},
    {&typeid(ExprWith), &Encoder::encodeWith},
    {&typeid(ExprIf), &Encoder::encodeIf},
    {&typeid(ExprAssert), &Encoder::encodeAssert},
    {&typeid(ExprOpNot), &Encoder::encodeNot},
    {&typeid(ExprOpEq), &Encoder::encodeBinOp<ExprOpEq, Tag::Eq>},
    {&typeid(ExprOpNEq), &Encoder::encodeBinOp<ExprOpNEq, Tag::NEq>},
    {&typeid(ExprOpAnd), &Encoder::encodeBinOp<ExprOpAnd, Tag::And>},
    {&typeid(ExprOpOr), &Encoder::encodeBinOp<ExprOpOr, Tag::Or>},
    {&typeid(ExprOpImpl), &Encoder::encodeBinOp<ExprOpImpl, Tag::Impl>},
    {&typeid(ExprOpConcatLists), &Encoder::encodeBinOp<ExprOpConcatLists, Tag::ConcatLists>},
    {&typeid(ExprOpUpdate), &Encoder::encodeBinOp<ExprOpUpdate, Tag::Update>},
    {&typeid(ExprConcatStrings), &Encoder::encodeConcatStrings},
    {&typeid(ExprPos), &Encoder::encodePos},
};

/**
 * What all expressions of a file have in common. This and everything else below is allocated like expressions, and thus
 * never destroyed.
 */
struct File
{
    Exprs & exprs;
    PosTable & positions;
    /** Kept alive by `Exprs`. */
    SourceAccessor * accessor;
    std::string_view dir;
    std::span<Symbol> symbols;
    std::span<Displacement> baseVars;
    /** The position of the first character. */
    uint32_t firstPos;
    /** Only smaller if the position table is full. */
    uint32_t size;
};

/**
 * An environment at runtime.
 */
struct Scope
{
    const Scope * up = nullptr;
    /**
     * The number of environments outside of this one. The base environment has 0.
     */
    Level depth = 0;
    /**
     * Maps the displacements of the variables when the file was encoded to their displacements now, or null if they are
     * the same. They depend on the order in which the symbols were created.
     */
    const Displacement * displs = nullptr;
    /**
     * The innermost `with`, and the `depth` of its environment.
     */
    ExprWith * with = nullptr;
    Level withDepth = 0;
};

/**
 * An expression that is decoded when it's evaluated for the first time. Apart from saving time and memory for all that
 * is never evaluated, this puts expressions that are used at the same time next to each other.
 */
class ExprLazy : public Expr
{
    const File & file;
    const Scope & scope;
    const uint8_t * data;
    uint32_t lastPos;
    /* If several threads need this at the same time, one of the results is dropped. */
    mutable std::atomic<Expr *> expr = nullptr;

public:
    ExprLazy(const File & file, const Scope & scope, const uint8_t * data, uint32_t lastPos)
        : file(file)
        , scope(scope)
        , data(data)
        , lastPos(lastPos)
    {
    }

    Expr & get() const
    {
        auto e = expr.load(std::memory_order_acquire);
        return e ? *e : decode();
    }

    void eval(EvalState & state, Env & env, Value & v) override
    {
        [[gnu::musttail]] return get().eval(state, env, v);
    }

    Value & evalRef(EvalState & state, Env & env, Value & v) override
    {
        return get().evalRef(state, env, v);
    }

    Value * maybeThunk(EvalState & state, Env & env) override
    {
        if (auto e = expr.load(std::memory_order_acquire)) [[gnu::musttail]]
            return e->maybeThunk(state, env);
        [[gnu::musttail]] return Expr::maybeThunk(state, env);
    }

    void show(const SymbolTable & symbols, std::ostream & str) const override
    {
        get().show(symbols, str);
    }

    PosIdx getPos() const override
    {
        return get().getPos();
    }

private:
    [[gnu::noinline]] Expr & decode() const;
};

/**
 * Reads what `Encoder` writes. In memory, expressions come before their parts.
 */
class Decoder
{
    const File & file;
    const Scope * scope;
    const uint8_t * p;
    uint32_t lastPos;

    std::pmr::polymorphic_allocator<char> & alloc()
    {
        return file.exprs.alloc;
    }

public:
    Decoder(const File & file, const Scope & scope, const uint8_t * p, uint32_t lastPos)
        : file(file)
        , scope(&scope)
        , p(p)
        , lastPos(lastPos)
    {
    }

    static Expr * decodeFile(
        std::string_view data,
        const SourcePath & path,
        DocCommentMap & docComments,
        Exprs & exprs,
        SymbolTable & symbolTable,
        const StaticEnv & baseEnv,
        PosTable & positions)
    {
        auto & file =
            *exprs.alloc.new_object<File>(File{.exprs = exprs, .positions = positions, .accessor = &*path.accessor});
        Decoder d(file, *exprs.alloc.new_object<Scope>(), (const uint8_t *) data.data(), 0);

        auto origin = positions.addOrigin(Pos::Origin(path), d.number());
        file.firstPos = positions.add(origin, 0).get();
        file.size = origin.size;

        if (d.byte()) {
            auto dir = path.path.parent();
            if (!dir)
                unreachable();
            file.dir = d.copy(dir->abs());
            exprs.addPath(path.accessor, "");
        }

        file.symbols = d.array<Symbol>(d.number());
        for (auto & symbol : file.symbols)
            symbol = symbolTable.create(d.string());

        file.baseVars = d.array<Displacement>(d.number());
        for (auto & displ : file.baseVars) {
            auto i = baseEnv.find(d.symbol());
            if (i == baseEnv.vars.end())
                unreachable();
            displ = i->second;
        }

        for (auto n = d.number(); n; n--) {
            auto pos = d.position();
            auto begin = d.position();
            docComments.emplace(pos, DocComment{begin, d.position()});
        }
        d.lastPos = 0;

        return d.expr();
    }

    Expr * expr()
    {
        auto tag = (Tag) byte();
        switch (tag) {

        case Tag::Var:
        case Tag::BaseVar:
        case Tag::WithVar: {
            auto e = file.exprs.add<ExprVar>(Symbol());
            bind(*e, tag);
            e->name = symbol();
            e->pos = position();
            return e;
        }

        case Tag::Int:
            return file.exprs.add<ExprInt>((NixInt::Inner) word());

        case Tag::Float:
            return file.exprs.add<ExprFloat>(std::bit_cast<NixFloat>(word()));

        case Tag::String:
            return file.exprs.add<ExprString>(alloc(), string());

        case Tag::Path:
            return pathLiteral();

        case Tag::Select:
        case Tag::SelectOr: {
            auto e = file.exprs.add<ExprSelect>(alloc(), position(), nullptr, std::span<const AttrName>(), nullptr);
            e->e = expr();
            auto path = attrPath();
            e->attrPathStart = path.data();
            e->nAttrPath = path.size();
            if (tag == Tag::SelectOr)
                e->def = expr();
            return e;
        }

        case Tag::HasAttr: {
            auto e = file.exprs.add<ExprOpHasAttr>(alloc(), nullptr, std::span<AttrName>());
            e->e = expr();
            e->attrPath = attrPath();
            return e;
        }

        case Tag::Attrs:
            return attrs(false);

        case Tag::RecAttrs: {
            auto outer = scope;
            auto e = attrs(true);
            e->recursive = true;
            scope = outer;
            return e;
        }

        case Tag::List: {
            auto e = file.exprs.add<ExprList>(alloc(), std::span<Expr *>());
            e->elems = array<Expr *>(number());
            for (auto & elem : e->elems)
                elem = expr();
            return e;
        }

        case Tag::Lambda:
            return lambda();

        case Tag::Call: {
            auto e = file.exprs.add<ExprCall>(position(), nullptr, std::pmr::vector<Expr *>());
            e->fun = expr();
            e->args.emplace(number(), alloc());
            for (auto & arg : *e->args)
                arg = expr();
            return e;
        }

        case Tag::Let: {
            auto e = file.exprs.add<ExprLet>(nullptr, nullptr);
            auto outer = scope;
            e->attrs = attrs(true);
            e->body = expr();
            scope = outer;
            return e;
        }

        case Tag::With: {
            auto e = file.exprs.add<ExprWith>(position(), nullptr, nullptr);
            e->attrs = expr();
            e->parentWith = scope->with;
            e->prevWith = scope->with ? scope->depth - scope->withDepth + 1 : 0;
            auto outer = scope;
            auto depth = outer->depth + 1;
            scope = alloc().new_object<Scope>(Scope{.up = outer, .depth = depth, .with = e, .withDepth = depth});
            e->body = expr();
            scope = outer;
            return e;
        }

        case Tag::If: {
            auto e = file.exprs.add<ExprIf>(position(), nullptr, nullptr, nullptr);
            e->cond = expr();
            e->then = expr();
            e->else_ = expr();
            return e;
        }

        case Tag::Assert: {
            auto e = file.exprs.add<ExprAssert>(position(), nullptr, nullptr);
            e->cond = expr();
            e->body = expr();
            return e;
        }

        case Tag::Not: {
            auto e = file.exprs.add<ExprOpNot>(nullptr);
            e->e = expr();
            return e;
        }

        case Tag::Eq:
            return binOp<ExprOpEq>();

        case Tag::NEq:
            return binOp<ExprOpNEq>();

        case Tag::And:
            return binOp<ExprOpAnd>();

        case Tag::Or:
            return binOp<ExprOpOr>();

        case Tag::Impl:
            return binOp<ExprOpImpl>();

        case Tag::ConcatLists:
            return binOp<ExprOpConcatLists>();

        case Tag::Update:
            return binOp<ExprOpUpdate>();

        case Tag::ConcatStrings:
        case Tag::Add: {
            auto e = file.exprs.add<ExprConcatStrings>(
                alloc(), position(), tag == Tag::ConcatStrings, std::span<std::pair<PosIdx, Expr *>>());
            e->es = array<std::pair<PosIdx, Expr *>>(number());
            for (auto & [pos, elem] : e->es) {
                pos = position();
                elem = expr();
            }
            return e;
        }

        case Tag::Pos:
            return file.exprs.add<ExprPos>(position());

        case Tag::Lazy: {
            auto size = number();
            auto e = file.exprs.add<ExprLazy>(file, *scope, p, lastPos);
            p += size;
            return e;
        }
        }

        unreachable();
    }

private:
    uint8_t byte()
    {
        return *p++;
    }

    [[gnu::always_inline]] uint64_t number()
    {
        uint64_t n = *p++;
        if (n < 0x80) [[likely]]
            return n;
        n &= 0x7f;
        for (unsigned shift = 7;; shift += 7) {
            uint64_t b = *p++;
            n |= (b & 0x7f) << shift;
            if (b < 0x80)
                return n;
        }
    }

    uint64_t word()
    {
        uint64_t n;
        memcpy(&n, p, sizeof(n));
        p += sizeof(n);
        return n;
    }

    std::string_view string()
    {
        auto size = number();
        std::string_view s((const char *) p, size);
        p += size;
        return s;
    }

    std::string_view copy(std::string_view s)
    {
        auto copy = array<char>(s.size());
        std::ranges::copy(s, copy.begin());
        return {copy.data(), copy.size()};
    }

    Symbol symbol()
    {
        return file.symbols[number()];
    }

    [[gnu::always_inline]] PosIdx position()
    {
        uint32_t diff = number();
        lastPos += (diff >> 1) ^ -(diff & 1);
        return lastPos && lastPos - 1 <= file.size ? PosIdx(file.firstPos + lastPos - 1) : noPos;
    }

    template<typename T>
    std::span<T> array(size_t n)
    {
        return {alloc().allocate_object<T>(n), n};
    }

    std::span<AttrName> attrPath()
    {
        auto path = array<AttrName>(number());
        for (auto & i : path)
            if (auto n = number())
                std::construct_at(&i, file.symbols[n - 1]);
            else
                std::construct_at(&i, expr());
        return path;
    }

    void bind(ExprVar & e, Tag tag)
    {
        if (tag == Tag::Var) {
            e.level = number();
            auto displ = number();
            auto s = scope;
            for (auto n = e.level; n; n--)
                s = s->up;
            e.displ = s->displs ? s->displs[displ] : displ;
        } else if (tag == Tag::BaseVar) {
            e.level = scope->depth;
            e.displ = file.baseVars[number()];
        } else {
            e.level = scope->depth - scope->withDepth;
            e.fromWith = scope->with;
        }
    }

    void addScope(const Displacement * displs)
    {
        scope = alloc().new_object<Scope>(Scope{
            .up = scope,
            .depth = scope->depth + 1,
            .displs = displs,
            .with = scope->with,
            .withDepth = scope->withDepth});
    }

    /**
     * Sort variables by their names. Returns where each of them went, for `Scope::displs`.
     */
    template<typename Names, typename Proj>
    const Displacement * sortNames(Names & names, Proj proj, Displacement first = 0)
    {
        if (std::ranges::is_sorted(names, {}, proj))
            return nullptr;
        std::ranges::sort(names, {}, proj);
        auto displs = array<Displacement>(first + names.size()).data();
        if (first)
            displs[0] = 0;
        for (Displacement i = 0; i < names.size(); i++)
            displs[first + names[i].number] = first + i;
        return displs;
    }

    /**
     * If `ownEnv`, adds a scope for the attributes, which the caller has to remove.
     */
    [[gnu::noinline]] ExprAttrs * attrs(bool ownEnv)
    {
        auto e = file.exprs.add<ExprAttrs>(position());
        e->attrs.reset();

        struct Name
        {
            Symbol name;
            Displacement number;
            AttrDef::Kind kind;
        };

        boost::container::small_vector<Name, 32> names(number());
        Displacement n = 0;
        for (auto & i : names) {
            i.name = symbol();
            i.number = n++;
            i.kind = (AttrDef::Kind) byte();
        }
        auto displs = sortNames(names, &Name::name);

        e->defs = array<AttrDef>(names.size());
        for (size_t i = 0; i < names.size(); i++) {
            auto & def = *std::construct_at(&e->defs[i]);
            def.kind = names[i].kind;
            def.name = names[i].name;
            def.displ = i;
        }

        auto forEachDef = [&](auto f) {
            for (size_t i = 0; i < names.size(); i++)
                f(e->defs[displs ? displs[i] : i]);
        };

        forEachDef([&](AttrDef & def) {
            if (def.kind == AttrDef::Kind::Inherited) {
                def.pos = position();
                auto var = file.exprs.add<ExprVar>(def.pos, def.name);
                bind(*var, (Tag) byte());
                def.e = var;
            }
        });

        if (ownEnv)
            addScope(displs);

        if (auto n = number()) {
            e->inheritFromExprs = std::make_unique<std::pmr::vector<Expr *>>(n - 1, alloc());
            for (auto & from : *e->inheritFromExprs)
                from = expr();
        }

        boost::container::small_vector<ExprInheritFrom *, 4> froms;

        forEachDef([&](AttrDef & def) {
            if (def.kind == AttrDef::Kind::Inherited)
                return;
            def.pos = position();
            if (def.kind == AttrDef::Kind::Plain) {
                def.e = expr();
                return;
            }
            auto i = number();
            if (i == froms.size()) {
                auto pos = position();
                froms.push_back(file.exprs.add<ExprInheritFrom>(pos, (Displacement) number()));
            }
            def.e = file.exprs.add<ExprSelect>(alloc(), def.pos, froms[i], def.name);
        });

        auto nDynamic = number();
        e->dynamicAttrs.emplace(alloc());
        e->dynamicAttrs->reserve(nDynamic);
        while (nDynamic--) {
            auto pos = position();
            auto name = expr();
            e->dynamicAttrs->emplace_back(name, expr(), pos);
        }

        return e;
    }

    [[gnu::noinline]] Expr * lambda()
    {
        auto flags = byte();
        auto pos = position();
        Symbol name, arg;
        DocComment docComment;
        if (flags & lambdaName)
            name = symbol();
        if (flags & lambdaArg)
            arg = symbol();
        if (flags & lambdaDoc) {
            docComment.begin = position();
            docComment.end = position();
        }

        ExprLambda * e;
        auto outer = scope;
        if (flags & lambdaFormals) {
            struct NumberedFormal : Formal
            {
                Displacement number;
                bool hasDefault;
            };

            boost::container::small_vector<NumberedFormal, 16> formals(number());
            Displacement n = 0;
            for (auto & i : formals) {
                i.name = symbol();
                i.pos = position();
                i.def = nullptr;
                i.number = n++;
                i.hasDefault = byte();
            }
            /* In the environment, the argument comes first. */
            Displacement first = arg ? 1 : 0;
            auto displs = sortNames(formals, &NumberedFormal::name, first);
            addScope(displs);

            boost::container::small_vector<Formal, 16> formals2(formals.begin(), formals.end());
            e = file.exprs.add<ExprLambda>(
                file.positions, alloc(), pos, arg, Formals{formals2, (flags & lambdaEllipsis) != 0}, nullptr);

            auto defs = e->getFormals()->formals;
            for (size_t i = 0; i < formals.size(); i++) {
                auto j = displs ? displs[first + i] - first : i;
                if (formals[j].hasDefault)
                    defs[j].def = expr();
            }
        } else {
            addScope(nullptr);
            e = file.exprs.add<ExprLambda>(pos, arg, nullptr);
        }
        e->name = name;
        e->docComment = docComment;
        e->body = expr();
        scope = outer;
        return e;
    }

    [[gnu::noinline]] Expr * pathLiteral()
    {
        auto literal = string();
        /* As in the parser. */
        std::string path(CanonPath(literal, CanonPath(file.dir)).abs());
        if (literal.size() > 1 && literal.back() == '/')
            path += '/';
        return file.exprs.add<ExprPath>(alloc(), *file.accessor, path);
    }

    template<typename T>
    Expr * binOp()
    {
        auto e = file.exprs.add<T>(position(), nullptr, nullptr);
        e->e1 = expr();
        e->e2 = expr();
        return e;
    }
};

Expr & ExprLazy::decode() const
{
    auto e = Decoder(file, scope, data, lastPos).expr();
    Expr * other = nullptr;
    return expr.compare_exchange_strong(other, e, std::memory_order_acq_rel) ? *e : *other;
}

} // namespace

std::optional<std::string> encodeExpr(const Expr & expr, const ParserRecord & record, const SymbolTable & symbols)
{
    if (record.impure)
        return std::nullopt;
    try {
        return Encoder(record).run(expr, symbols);
    } catch (NotEncodable &) {
        return std::nullopt;
    }
}

Expr * decodeExpr(
    std::string_view data,
    const SourcePath & path,
    DocCommentMap & docComments,
    Exprs & exprs,
    SymbolTable & symbols,
    const StaticEnv & baseEnv,
    PosTable & positions)
{
    return Decoder::decodeFile(data, path, docComments, exprs, symbols, baseEnv, positions);
}

Expr & resolveLazyExpr(Expr & e)
{
    auto lazy = dynamic_cast<ExprLazy *>(&e);
    return lazy ? lazy->get() : e;
}

} // namespace nix
