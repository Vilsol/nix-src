#include "nix/expr/value-to-json.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/store/store-api.hh"
#include "nix/util/append-escaped.hh"
#include "nix/util/signals.hh"
#include "nix/expr/parallel-eval.hh"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <nlohmann/json.hpp>

namespace nix {

using json = nlohmann::json;

bool printJSONString(std::string & out, std::string_view s)
{
    /* The library knows best how to validate UTF-8, and how to print
       control characters for which there is no short form. */
    unsigned char special = 0;
    for (unsigned char c : s)
        special |= (c >= 0x80) | ((c < '\b') | (c == '\v') | ((c > '\r') & (c < 0x20)));
    if (special) {
        try {
            out += json(s).dump();
            return true;
        } catch (json::exception &) {
            return false;
        }
    }

    static constexpr auto escapes = [] {
        std::array<char, 256> escapes{};
        escapes['"'] = '"';
        escapes['\\'] = '\\';
        escapes['\b'] = 'b';
        escapes['\f'] = 'f';
        escapes['\n'] = 'n';
        escapes['\r'] = 'r';
        escapes['\t'] = 't';
        return escapes;
    }();

    out += '"';
    appendEscaped(out, s, [](unsigned char c) { return escapes[c]; });
    out += '"';
    return true;
}

namespace {

/**
 * Where to put a value in a JSON tree.
 */
struct JSONTree
{
    json & res;

    void put(auto && value) const
    {
        res = std::forward<decltype(value)>(value);
    }

    void putJSON(json value) const
    {
        res = std::move(value);
    }

    void putObject(auto && putMembers) const
    {
        res = json::object();
        putMembers([&](std::string_view name, auto && putValue) {
            putValue(JSONTree{res.emplace(name, json()).first.value()});
        });
    }

    void putArray(auto && putElems) const
    {
        res = json::array();
        putElems([&](auto && putValue) {
            res.push_back(json());
            putValue(JSONTree{res.back()});
        });
    }
};

/**
 * Writes the same text as `JSONTree` followed by `json::dump()`.
 */
struct JSONText
{
    struct Member
    {
        std::string_view name;
        size_t start, size;
    };

    struct State
    {
        std::string & out;
        /**
         * Members of all objects that are being written.
         */
        std::vector<Member> members;
        bool valid = true;
    };

    State & state;

    void put(std::nullptr_t) const
    {
        state.out += "null";
    }

    void put(bool value) const
    {
        state.out += value ? "true" : "false";
    }

    void put(NixInt::Inner value) const
    {
        state.out += std::to_string(value);
    }

    void put(std::string_view value) const
    {
        state.valid &= printJSONString(state.out, value);
    }

    void putJSON(const json & value) const
    {
        try {
            state.out += value.dump();
        } catch (json::exception &) {
            state.valid = false;
        }
    }

    void putObject(auto && putMembers) const
    {
        auto & [out, members, valid] = state;
        out += '{';
        const auto firstStart = out.size();
        const auto firstMember = members.size();

        putMembers([&](std::string_view name, auto && putValue) {
            const auto start = out.size();
            put(name);
            out += ':';
            putValue(*this);
            out += ',';
            members.push_back({name, start, out.size() - start});
        });

        /* The order of evaluation is observable, so sort afterwards. */
        auto ours = std::ranges::subrange(members.begin() + firstMember, members.end());
        if (!std::ranges::is_sorted(ours, {}, &Member::name)) {
            std::ranges::sort(ours, {}, &Member::name);
            std::string sorted;
            sorted.reserve(out.size() - firstStart);
            for (auto & member : ours)
                sorted.append(out, member.start, member.size);
            out.replace(firstStart, out.npos, sorted);
        }

        if (ours.empty())
            out += '}';
        else
            out.back() = '}';
        members.resize(firstMember);
    }

    void putArray(auto && putElems) const
    {
        auto & out = state.out;
        bool empty = true;
        out += '[';
        putElems([&](auto && putValue) {
            putValue(*this);
            out += ',';
            empty = false;
        });
        if (empty)
            out += ']';
        else
            out.back() = ']';
    }
};

} // namespace

static void
putValue(EvalState & state, bool strict, Value & v, PosIdx pos, auto node, NixStringContext & context, bool copyToStore)
{
    if (strict && state.executor->enabled && !Executor::amWorkerThread)
        state.forceValueDeepParallel(v, pos);

    auto recurse = [&](this const auto & recurse, auto node, Value & v, PosIdx pos, bool copyToStore) -> void {
        checkInterrupt();

        auto _level = state.addCallDepth(pos);

        if (strict)
            state.forceValue(v, pos);

        switch (v.peekType()) {

        case nInt:
            node.put(v.integer().value);
            break;

        case nBool:
            node.put(v.boolean());
            break;

        case nString: {
            copyContext(v, context);
            node.put(v.string_view());
            break;
        }

        case nPath:
            if (copyToStore)
                node.put(state.store->printStorePath(state.copyPathToStore(context, v.path(), v.determinePos(pos))));
            else
                node.put(v.path().path.abs());
            break;

        case nNull:
            node.put(nullptr);
            break;

        case nAttrs: {
            state.peelToStringOutPath(
                pos, v, /*checkToStringReturn=*/true, [&](Value * peeled, bool cameThroughToString) -> void {
                    if (peeled->type() != nAttrs) {
                        // Historical quirk preserved here for reproducibility:
                        // In some coercions, Nix would coerce paths to a raw string
                        // if they came from a __toString result.
                        return recurse(node, *peeled, pos, copyToStore && !cameThroughToString);
                    }
                    // Peelable attrs handled. Returned attrs are not peelable.
                    // Quirk: builtins.toJSON { outPath.foo = true; } == "{\"foo\":true}"
                    // All that remains is to return a JSON object.
                    node.putObject([&](auto && putMember) {
                        for (auto & a : *peeled->attrs())
                            putMember(state.symbols[a.name], [&](auto node) {
                                try {
                                    recurse(node, *a.value, a.pos, copyToStore);
                                } catch (Error & e) {
                                    e.addTrace(
                                        state.positions[a.pos],
                                        HintFmt("while evaluating attribute '%1%'", state.symbols[a.name]));
                                    throw;
                                }
                            });
                    });
                });
            break;
        }

        case nList: {
            node.putArray([&](auto && putElem) {
                for (const auto & [i, elem] : enumerate(v.listView()))
                    putElem([&](auto node) {
                        try {
                            recurse(node, *elem, pos, copyToStore);
                        } catch (Error & e) {
                            e.addTrace(state.positions[pos], HintFmt("while evaluating list element at index %1%", i));
                            throw;
                        }
                    });
            });
            break;
        }

        case nExternal: {
            node.putJSON(v.external()->printValueAsJSON(state, strict, context, copyToStore));
            break;
        }

        case nFloat:
            node.putJSON(v.fpoint());
            break;

        case nThunk:
        case nFailed:
        case nFunction:
            state.error<TypeError>("cannot convert %1% to JSON", showType(v)).atPos(v.determinePos(pos)).debugThrow();
        }
    };

    recurse(node, v, pos, copyToStore);
}

// TODO: rename. It doesn't print.
json printValueAsJSON(
    EvalState & state, bool strict, Value & v, const PosIdx pos, NixStringContext & context, bool copyToStore)
{
    json res;
    putValue(state, strict, v, pos, JSONTree{res}, context, copyToStore);
    return res;
}

bool printValueAsJSON(
    EvalState & state,
    bool strict,
    Value & v,
    const PosIdx pos,
    std::string & out,
    NixStringContext & context,
    bool copyToStore)
{
    JSONText::State text{.out = out};
    putValue(state, strict, v, pos, JSONText{text}, context, copyToStore);
    return text.valid;
}

void JSONSerializationError::anchor() {}

void printValueAsJSON(
    EvalState & state,
    bool strict,
    Value & v,
    const PosIdx pos,
    std::ostream & str,
    NixStringContext & context,
    bool copyToStore)
{
    try {
        std::string out;
        if (!printValueAsJSON(state, strict, v, pos, out, context, copyToStore))
            /* Throws an error that says what is wrong. */
            out = printValueAsJSON(state, strict, v, pos, context, copyToStore).dump();
        str << out;
    } catch (nlohmann::json::exception & e) {
        throw JSONSerializationError("JSON serialization error: %s", e.what());
    }
}

json ExternalValueBase::printValueAsJSON(
    EvalState & state, bool strict, NixStringContext & context, bool copyToStore) const
{
    state.error<TypeError>("cannot convert %1% to JSON", showType()).debugThrow();
}

} // namespace nix
