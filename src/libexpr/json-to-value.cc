#include "nix/expr/json-to-value.hh"
#include "nix/expr/value.hh"
#include "nix/expr/eval.hh"

#include <charconv>
#include <cmath>
#include <limits>
#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace nix {

namespace {

// for more information, refer to
// https://github.com/nlohmann/json/blob/master/include/nlohmann/detail/input/json_sax.hpp
class JSONSax : nlohmann::json_sax<json>
{
    class JSONState
    {
    protected:
        std::unique_ptr<JSONState> parent;

        /**
         * The value being built by this state, or null. Kept alive by
         * `JSONSax::rootValues`.
         */
        Value * v = nullptr;

        /**
         * Reference to `JSONSax::rootValues`.
         */
        ValueVector & rootValues;

    public:
        virtual std::unique_ptr<JSONState> resolve(EvalState &)
        {
            throw std::logic_error("tried to close toplevel json parser state");
        }

        explicit JSONState(std::unique_ptr<JSONState> && p)
            : parent(std::move(p))
            , rootValues(parent->rootValues)
        {
        }

        JSONState(Value * v, ValueVector & rootValues)
            : v(v)
            , rootValues(rootValues)
        {
        }

        JSONState(JSONState & p) = delete;

        Value & value(EvalState & state)
        {
            if (!v) {
                /* Root the value for the duration of the parse (see
                   `JSONSax::rootValues`). Note: don't pass `v` to
                   `push_back()`: this object is not scanned by the GC,
                   and `push_back()` may allocate (and thus trigger a
                   GC) before copying its argument, so the new value
                   must be held in a local variable until then. */
                auto v2 = state.allocValue();
                rootValues.push_back(v2);
                v = v2;
            }
            return *v;
        }

        virtual ~JSONState() {}

        virtual void add() {}
    };

    class JSONObjectState : public JSONState
    {
        using JSONState::JSONState;

        /**
         * Note: deliberately not `ValueMap`: the values are rooted via
         * `JSONSax::rootValues`, so there is no need for a GC-visible
         * (uncollectable) container, whose allocations would take the
         * global GC allocation lock. The inline capacity avoids a heap
         * allocation for small objects.
         */
        boost::container::small_vector<std::pair<Symbol, Value *>, 16> attrs;

        std::unique_ptr<JSONState> resolve(EvalState & state) override
        {
            /* JSON allows duplicate keys, and the last occurrence
               wins. `Bindings` requires unique keys, so drop all but
               the last entry of every run of equal keys. The stable
               sort keeps equal keys in insertion order. */
            std::stable_sort(
                attrs.begin(), attrs.end(), [](const auto & a, const auto & b) { return a.first < b.first; });
            auto attrs2 = state.buildBindings(attrs.size());
            for (auto i = attrs.begin(); i != attrs.end(); ++i)
                if (std::next(i) == attrs.end() || std::next(i)->first != i->first)
                    attrs2.insert(i->first, i->second);
            parent->value(state).mkAttrs(attrs2.alreadySorted());
            return std::move(parent);
        }

        void add() override
        {
            v = nullptr;
        }
    public:
        void key(string_t & name, EvalState & state)
        {
            forceNoNullByte(name);
            attrs.emplace_back(state.symbols.create(name), &value(state));
        }
    };

    class JSONListState : public JSONState
    {
        using JSONState::JSONState;

        /**
         * Note: deliberately not `ValueVector` (see
         * `JSONObjectState::attrs`).
         */
        boost::container::small_vector<Value *, 16> values;

        std::unique_ptr<JSONState> resolve(EvalState & state) override
        {
            auto list = state.buildList(values.size());
            for (const auto & [n, v2] : enumerate(list))
                v2 = values[n];
            parent->value(state).mkList(list);
            return std::move(parent);
        }

        void add() override
        {
            values.push_back(v);
            v = nullptr;
        }
    };

    EvalState & state;

    /**
     * Keeps all values allocated during the parse alive. This is the
     * only GC-visible container of the parser: the per-node containers
     * in `JSONObjectState`/`JSONListState` use ordinary allocators,
     * since GC-visible (uncollectable) allocations take the global GC
     * allocation lock, and a big JSON document would otherwise do one
     * or more of them per object/array node — a significant source of
     * lock contention during parallel evaluation.
     */
    ValueVector rootValues;

    std::unique_ptr<JSONState> rs;

public:
    JSONSax(EvalState & state, Value & v)
        : state(state)
        , rs(new JSONState(&v, rootValues)) {};

    bool null() override
    {
        rs->value(state).mkNull();
        rs->add();
        return true;
    }

    bool boolean(bool val) override
    {
        rs->value(state).mkBool(val);
        rs->add();
        return true;
    }

    bool number_integer(number_integer_t val) override
    {
        rs->value(state).mkInt(val);
        rs->add();
        return true;
    }

    bool number_unsigned(number_unsigned_t val_) override
    {
        if (val_ > std::numeric_limits<NixInt::Inner>::max()) {
            throw Error("unsigned json number %1% outside of Nix integer range", val_);
        }
        NixInt::Inner val = val_;
        rs->value(state).mkInt(val);
        rs->add();
        return true;
    }

    bool number_float(number_float_t val, const string_t & s) override
    {
        rs->value(state).mkFloat(val);
        rs->add();
        return true;
    }

    bool string(string_t & val) override
    {
        forceNoNullByte(val);
        rs->value(state).mkString(val, state.mem);
        rs->add();
        return true;
    }

#if NLOHMANN_JSON_VERSION_MAJOR >= 3 && NLOHMANN_JSON_VERSION_MINOR >= 8
    bool binary(binary_t &) override
    {
        // This function ought to be unreachable
        assert(false);
        return true;
    }
#endif

    bool start_object(std::size_t len) override
    {
        rs = std::make_unique<JSONObjectState>(std::move(rs));
        return true;
    }

    bool key(string_t & name) override
    {
        dynamic_cast<JSONObjectState *>(rs.get())->key(name, state);
        return true;
    }

    bool end_object() override
    {
        rs = rs->resolve(state);
        rs->add();
        return true;
    }

    bool end_array() override
    {
        return end_object();
    }

    bool start_array(size_t len) override
    {
        rs = std::make_unique<JSONListState>(std::move(rs));
        return true;
    }

    bool parse_error(std::size_t, const std::string &, const nlohmann::detail::exception & ex) override
    {
        throw JSONParseError("%s", ex.what());
    }
};

/**
 * A parser for valid JSON that reads strings eight characters at a time and copies them only once, unlike the one of
 * nlohmann. It gives up on everything unusual, so that nlohmann's parser decides what is an error and how it looks.
 */
class FastJSONParser
{
    struct Elem
    {
        Symbol name;
        uint32_t index;
        Value * value;
    };

    static constexpr size_t maxDepth = 128;

    EvalState & state;
    const char * p;
    const char * const end;

    /**
     * The elements so far of all the lists and objects that contain the current position. They are only reachable from
     * here for the garbage collector.
     */
    std::vector<Elem, traceable_allocator<Elem>> elems;

    /**
     * The current string, if it has escape sequences.
     */
    std::string unescaped;

    void skipSpace()
    {
        while (p != end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t'))
            p++;
    }

    bool accept(char c)
    {
        skipSpace();
        if (p == end || *p != c)
            return false;
        p++;
        return true;
    }

    bool acceptLiteral(std::string_view s)
    {
        if (!std::string_view(p, end).starts_with(s))
            return false;
        p += s.size();
        return true;
    }

    /**
     * Whether the next eight characters are ASCII and neither control characters, quotes nor backslashes. May wrongly
     * say no.
     */
    bool nextArePlain() const
    {
        if (end - p < 8)
            return false;
        constexpr uint64_t ones = 0x0101010101010101;
        uint64_t x;
        std::memcpy(&x, p, 8);
        return !((x | (x - ones * 0x20) | ((x ^ ones * '"') - ones) | ((x ^ ones * '\\') - ones)) & ones * 0x80);
    }

    bool skipUTF8()
    {
        auto at = [&](size_t i) -> unsigned char { return i < size_t(end - p) ? p[i] : 0; };
        auto isTail = [&](size_t i) { return (at(i) & 0xc0) == 0x80; };
        auto c = at(0), c2 = at(1);
        size_t length;
        if (c >= 0xc2 && c <= 0xdf)
            length = 2;
        else if (c >= 0xe0 && c <= 0xef && !(c == 0xe0 && c2 < 0xa0) && !(c == 0xed && c2 > 0x9f))
            length = 3;
        else if (c >= 0xf0 && c <= 0xf4 && !(c == 0xf0 && c2 < 0x90) && !(c == 0xf4 && c2 > 0x8f))
            length = 4;
        else
            return false;
        for (size_t i = 1; i < length; i++)
            if (!isTail(i))
                return false;
        p += length;
        return true;
    }

    std::optional<uint32_t> parseHex4()
    {
        uint32_t n = 0;
        if (end - p < 4)
            return {};
        auto [last, err] = std::from_chars(p, p + 4, n, 16);
        if (err != std::errc() || last != p + 4)
            return {};
        p += 4;
        return n;
    }

    bool parseEscape()
    {
        if (p == end)
            return false;
        switch (*p++) {
        case '"':
            unescaped += '"';
            return true;
        case '\\':
            unescaped += '\\';
            return true;
        case '/':
            unescaped += '/';
            return true;
        case 'b':
            unescaped += '\b';
            return true;
        case 'f':
            unescaped += '\f';
            return true;
        case 'n':
            unescaped += '\n';
            return true;
        case 'r':
            unescaped += '\r';
            return true;
        case 't':
            unescaped += '\t';
            return true;
        case 'u': {
            auto n = parseHex4();
            /* Nix strings cannot contain NUL. */
            if (!n || *n == 0 || (*n >= 0xdc00 && *n <= 0xdfff))
                return false;
            auto c = *n;
            if (c >= 0xd800 && c <= 0xdbff) {
                if (!acceptLiteral("\\u"))
                    return false;
                auto low = parseHex4();
                if (!low || *low < 0xdc00 || *low > 0xdfff)
                    return false;
                c = 0x10000 + ((c - 0xd800) << 10) + (*low - 0xdc00);
            }
            if (c < 0x80)
                unescaped += c;
            else if (c < 0x800) {
                unescaped += 0xc0 | c >> 6;
                unescaped += 0x80 | (c & 0x3f);
            } else if (c < 0x10000) {
                unescaped += 0xe0 | c >> 12;
                unescaped += 0x80 | (c >> 6 & 0x3f);
                unescaped += 0x80 | (c & 0x3f);
            } else {
                unescaped += 0xf0 | c >> 18;
                unescaped += 0x80 | (c >> 12 & 0x3f);
                unescaped += 0x80 | (c >> 6 & 0x3f);
                unescaped += 0x80 | (c & 0x3f);
            }
            return true;
        }
        default:
            return false;
        }
    }

    /**
     * Parse a string after its opening quote. The result is valid until the next call.
     */
    std::optional<std::string_view> parseString()
    {
        auto start = p;
        bool hasEscapes = false;

        while (true) {
            while (nextArePlain())
                p += 8;
            if (p == end)
                return {};
            unsigned char c = *p;
            if (c == '"') {
                std::string_view rest(start, p++);
                if (!hasEscapes)
                    return rest;
                unescaped += rest;
                return std::string_view(unescaped);
            } else if (c == '\\') {
                if (!hasEscapes)
                    unescaped.clear();
                hasEscapes = true;
                unescaped.append(start, p++);
                if (!parseEscape())
                    return {};
                start = p;
            } else if (c >= 0x80) {
                if (!skipUTF8())
                    return {};
            } else if (c < 0x20)
                return {};
            else
                p++;
        }
    }

    bool parseNumber(Value & v)
    {
        auto isDigit = [&] { return p != end && *p >= '0' && *p <= '9'; };
        auto skipDigits = [&] {
            auto start = p;
            while (isDigit())
                p++;
            return p - start;
        };

        auto start = p;
        if (*p == '-')
            p++;
        auto digits = p;
        auto count = skipDigits();
        if (count == 0 || (count > 1 && *digits == '0'))
            return false;

        if (p != end && (*p == '.' || *p == 'e' || *p == 'E')) {
            if (*p == '.') {
                p++;
                if (!skipDigits())
                    return false;
            }
            if (p != end && (*p == 'e' || *p == 'E')) {
                p++;
                if (p != end && (*p == '+' || *p == '-'))
                    p++;
                if (!skipDigits())
                    return false;
            }
            NixFloat f;
            auto [last, err] = std::from_chars(start, p, f);
            if (err != std::errc() || last != p || !std::isfinite(f))
                return false;
            v.mkFloat(f);
            return true;
        }

        NixInt::Inner n;
        if (std::from_chars(start, p, n).ec != std::errc())
            return false;
        v.mkInt(n);
        return true;
    }

    Value & addElem(Symbol name)
    {
        auto v = state.allocValue();
        elems.push_back({name, (uint32_t) elems.size(), v});
        return *v;
    }

    bool parseList(Value & v, size_t depth)
    {
        auto start = elems.size();
        if (!accept(']')) {
            do
                if (!parseValue(addElem({}), depth))
                    return false;
            while (accept(','));
            if (!accept(']'))
                return false;
        }
        auto list = state.buildList(elems.size() - start);
        for (const auto & [n, v2] : enumerate(list))
            v2 = elems[start + n].value;
        v.mkList(list);
        elems.resize(start);
        return true;
    }

    bool parseObject(Value & v, size_t depth)
    {
        auto start = elems.size();
        if (!accept('}')) {
            do {
                if (!accept('"'))
                    return false;
                auto name = parseString();
                if (!name)
                    return false;
                auto & value = addElem(state.symbols.create(*name));
                if (!accept(':') || !parseValue(value, depth))
                    return false;
            } while (accept(','));
            if (!accept('}'))
                return false;
        }
        /* As in `JSONSax`, the last of several equal keys wins. Not a stable sort, since that would hide values from
           the garbage collector in a buffer of its own. */
        std::span attrs(elems.begin() + start, elems.end());
        std::ranges::sort(attrs, {}, [](const Elem & e) { return std::pair(e.name, e.index); });
        auto attrs2 = state.buildBindings(attrs.size());
        for (size_t i = 0; i < attrs.size(); ++i)
            if (i + 1 == attrs.size() || attrs[i + 1].name != attrs[i].name)
                attrs2.insert(attrs[i].name, attrs[i].value);
        v.mkAttrs(attrs2.alreadySorted());
        elems.resize(start);
        return true;
    }

    bool parseValue(Value & v, size_t depth)
    {
        if (accept('"')) {
            auto s = parseString();
            if (!s)
                return false;
            v.mkString(*s, state.mem);
            return true;
        }
        if (p == end)
            return false;
        switch (*p) {
        case '{':
            p++;
            return depth < maxDepth && parseObject(v, depth + 1);
        case '[':
            p++;
            return depth < maxDepth && parseList(v, depth + 1);
        case 't':
            v.mkBool(true);
            return acceptLiteral("true");
        case 'f':
            v.mkBool(false);
            return acceptLiteral("false");
        case 'n':
            v.mkNull();
            return acceptLiteral("null");
        default:
            return parseNumber(v);
        }
    }

public:
    FastJSONParser(EvalState & state, std::string_view s)
        : state(state)
        , p(s.data())
        , end(s.data() + s.size())
    {
    }

    bool parse(Value & v)
    {
        if (!parseValue(v, 0))
            return false;
        skipSpace();
        return p == end;
    }
};

} // namespace

void parseJSON(EvalState & state, const std::string_view & s_, Value & v)
{
    if (Value v2; FastJSONParser(state, s_).parse(v2)) {
        v = v2;
        return;
    }

    JSONSax parser(state, v);
    bool res = json::sax_parse(s_, &parser);
    if (!res)
        throw JSONParseError("Invalid JSON Value");
}

void JSONParseError::anchor() {}

} // namespace nix
