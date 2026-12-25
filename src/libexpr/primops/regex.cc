#include "nix/expr/primops.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/util/strings.hh"
#include "nix/util/util.hh"

#include <boost/unordered/concurrent_flat_map.hpp>

#include <regex>

namespace nix {

static inline Value * mkString(EvalState & state, const std::csub_match & match)
{
    Value * v = state.allocValue();
    v->mkString({match.first, match.second}, state.mem);
    return v;
}

namespace {

struct RegexCache : EvalState::Extension
{
    /**
     * The results for the strings that a regex was applied to, as evaluations do that to the same strings over and
     * over again. Null if the regex did not match.
     */
    using Results = boost::concurrent_flat_map<
        std::string,
        Value *,
        StringViewHash,
        std::equal_to<>,
        gc_root_allocator<std::pair<const std::string, Value *>>>;

    struct Regex
    {
        const std::regex regex;
        Results matches;
        Results splits;

        Regex(const char * s, size_t count)
            : regex(s, count, std::regex::extended)
        {
        }
    };

    static constexpr size_t maxStringSize = 1024;
    static constexpr size_t maxResultsSize = 32 * 1024 * 1024;

    boost::concurrent_flat_map<std::string, ref<Regex>, StringViewHash, std::equal_to<>> cache;

    /**
     * Roughly the memory used by all results.
     */
    std::atomic<size_t> resultsSize = 0;

    ref<Regex> get(std::string_view re)
    {
        std::optional<ref<Regex>> regex;
        if (!cache.cvisit(re, [&regex](const auto & kv) { regex = kv.second; }))
            cache.try_emplace_and_cvisit(
                re,
                make_ref<Regex>(re.data(), re.size()),
                [&regex](const auto & kv) { regex = kv.second; },
                [&regex](const auto & kv) { regex = kv.second; });
        return *regex;
    }

    Value * getResult(Results & results, std::string_view s, auto && compute)
    {
        Value * result = nullptr;
        if (results.cvisit(s, [&result](const auto & kv) { result = kv.second; }))
            return result;

        result = compute();

        if (s.size() <= maxStringSize) {
            size_t size = 64 + s.size();
            if (result)
                /* A pointer, a value and a short string per element, and `split` has nested lists. */
                size += 2 * s.size() + 64 * result->listSize();
            if (resultsSize.fetch_add(size, std::memory_order_relaxed) + size > maxResultsSize) {
                resultsSize.store(size, std::memory_order_relaxed);
                cache.visit_all([](auto & kv) {
                    kv.second->matches.clear();
                    kv.second->splits.clear();
                });
            }
            results.emplace(s, result);
        }

        return result;
    }
};

} // namespace

static EvalState::RegisterExtension<RegexCache> rRegexCache;

void prim_match(EvalState & state, CallSite callSite, Value * const * args, Value & v)
{
    auto re = state.forceStringNoCtx(*args[0], noPos, "while evaluating the first argument passed to builtins.match");

    try {

        auto & cache = state.getExtension(rRegexCache);
        auto regex = cache.get(re);

        const auto str =
            state.forceString(*args[1], noPos, "while evaluating the second argument passed to builtins.match");

        auto result = cache.getResult(regex->matches, str, [&]() -> Value * {
            std::cmatch match;
            if (!std::regex_match(str.begin(), str.end(), match, regex->regex))
                return nullptr;

            // the first match is the whole string
            auto list = state.buildList(match.size() - 1);
            for (const auto & [i, v2] : enumerate(list))
                if (!match[i + 1].matched)
                    v2 = &Value::vNull;
                else
                    v2 = mkString(state, match[i + 1]);
            return state.allocValue(list);
        });

        if (result)
            v = *result;
        else
            v.mkNull();

    } catch (std::regex_error & e) {
        if (e.code() == std::regex_constants::error_space) {
            // limit is _GLIBCXX_REGEX_STATE_LIMIT for libstdc++
            state.error<EvalError>("memory limit exceeded by regular expression '%s'", re).atPos(noPos).debugThrow();
        } else
            state.error<EvalError>("invalid regular expression '%s'", re).atPos(noPos).debugThrow();
    }
}

static RegisterPrimOp primop_match({
    .name = "__match",
    .args = {"regex", "str"},
    .doc = R"s(
      Returns a list if the [extended POSIX regular
      expression](http://pubs.opengroup.org/onlinepubs/9699919799/basedefs/V1_chap09.html#tag_09_04)
      *regex* matches *str* precisely, otherwise returns `null`. Each item
      in the list is a regex group.

      ```nix
      builtins.match "ab" "abc"
      ```

      Evaluates to `null`.

      ```nix
      builtins.match "abc" "abc"
      ```

      Evaluates to `[ ]`.

      ```nix
      builtins.match "a(b)(c)" "abc"
      ```

      Evaluates to `[ "b" "c" ]`.

      ```nix
      builtins.match "[[:space:]]+([[:upper:]]+)[[:space:]]+" "  FOO   "
      ```

      Evaluates to `[ "FOO" ]`.
    )s",
    .impl = prim_match,
});

/* Split a string with a regular expression, and return a list of the
   non-matching parts interleaved by the lists of the matching groups. */
void prim_split(EvalState & state, CallSite callSite, Value * const * args, Value & v)
{
    auto re = state.forceStringNoCtx(*args[0], noPos, "while evaluating the first argument passed to builtins.split");

    try {

        auto & cache = state.getExtension(rRegexCache);
        auto regex = cache.get(re);

        const auto str =
            state.forceString(*args[1], noPos, "while evaluating the second argument passed to builtins.split");

        auto result = cache.getResult(regex->splits, str, [&]() -> Value * {
            auto begin = std::cregex_iterator(str.begin(), str.end(), regex->regex);
            auto end = std::cregex_iterator();

            // Any matches results are surrounded by non-matching results.
            const size_t len = std::distance(begin, end);
            if (len == 0)
                return nullptr;

            auto list = state.buildList(2 * len + 1);
            size_t idx = 0;

            for (auto i = begin; i != end; ++i) {
                assert(idx <= 2 * len + 1 - 3);
                const auto & match = *i;

                // Add a string for non-matched characters.
                list[idx++] = mkString(state, match.prefix());

                // Add a list for matched substrings.
                const size_t slen = match.size() - 1;

                // Start at 1, because the first match is the whole string.
                auto list2 = state.buildList(slen);
                for (const auto & [si, v2] : enumerate(list2)) {
                    if (!match[si + 1].matched)
                        v2 = &Value::vNull;
                    else
                        v2 = mkString(state, match[si + 1]);
                }

                list[idx++] = state.allocValue(list2);

                // Add a string for non-matched suffix characters.
                if (idx == 2 * len)
                    list[idx++] = mkString(state, match.suffix());
            }

            assert(idx == 2 * len + 1);

            return state.allocValue(list);
        });

        if (result) {
            /* Don't share the lists of substrings, since printing shows shared ones as `«repeated»`. */
            auto list = state.buildList(result->listSize());
            for (const auto & [n, elem] : enumerate(result->listView()))
                list[n] = elem->isList() ? state.allocValue(*elem) : elem;
            v.mkList(list);
        } else {
            // The string itself, which keeps its context.
            auto list = state.buildList(1);
            list[0] = args[1];
            v.mkList(list);
        }

    } catch (std::regex_error & e) {
        if (e.code() == std::regex_constants::error_space) {
            // limit is _GLIBCXX_REGEX_STATE_LIMIT for libstdc++
            state.error<EvalError>("memory limit exceeded by regular expression '%s'", re).atPos(noPos).debugThrow();
        } else
            state.error<EvalError>("invalid regular expression '%s'", re).atPos(noPos).debugThrow();
    }
}

static RegisterPrimOp primop_split({
    .name = "__split",
    .args = {"regex", "str"},
    .doc = R"s(
      Returns a list composed of non matched strings interleaved with the
      lists of the [extended POSIX regular
      expression](http://pubs.opengroup.org/onlinepubs/9699919799/basedefs/V1_chap09.html#tag_09_04)
      *regex* matches of *str*. Each item in the lists of matched
      sequences is a regex group.

      ```nix
      builtins.split "(a)b" "abc"
      ```

      Evaluates to `[ "" [ "a" ] "c" ]`.

      ```nix
      builtins.split "([ac])" "abc"
      ```

      Evaluates to `[ "" [ "a" ] "b" [ "c" ] "" ]`.

      ```nix
      builtins.split "(a)|(c)" "abc"
      ```

      Evaluates to `[ "" [ "a" null ] "b" [ null "c" ] "" ]`.

      ```nix
      builtins.split "([[:upper:]]+)" " FOO "
      ```

      Evaluates to `[ " " [ "FOO" ] " " ]`.
    )s",
    .impl = prim_split,
});

} // namespace nix
