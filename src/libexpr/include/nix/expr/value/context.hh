#pragma once
///@file

#include "nix/util/comparator.hh"
#include "nix/util/fun.hh"
#include "nix/store/derived-path.hh"
#include "nix/util/variant-wrapper.hh"

#include <nlohmann/json_fwd.hpp>

namespace nix {

class BadNixStringContextElem final : public CloneableError<BadNixStringContextElem, Error>
{
    void anchor() override;

public:
    std::string_view raw;

    template<typename... Args>
    BadNixStringContextElem(std::string_view raw_, Args &&... args)
        : CloneableError("")
    {
        raw = raw_;
        auto hf = HintFmt(std::forward<Args>(args)...);
        err.msg = HintFmt("Bad String Context element: %1%: %2%", Uncolored(hf.str()), raw);
    }
};

/**
 * @todo This should be renamed to `StringContextBuilderElem`, since:
 *
 * 1. We use `*Builder` for off-heap temporary data structures
 *
 * 2. The `Nix*` is totally redundant. (And my mistake from a long time
 * ago.)
 */
struct NixStringContextElem
{
    /**
     * Plain opaque path to some store object.
     *
     * Encoded as just the path: `<path>`.
     */
    using Opaque = SingleDerivedPath::Opaque;

    /**
     * Path to a derivation and its entire build closure.
     *
     * The path doesn't just refer to derivation itself and its closure, but
     * also all outputs of all derivations in that closure (including the
     * root derivation).
     *
     * Encoded in the form `=<drvPath>`.
     */
    struct DrvDeep
    {
        StorePath drvPath;

        GENERATE_CMP(DrvDeep, me->drvPath);
    };

    /**
     * Derivation output.
     *
     * Encoded in the form `!<output>!<drvPath>`.
     */
    using Built = SingleDerivedPath::Built;

    /**
     * A store path that will not result in a store reference when
     * used in a derivation or toFile.
     *
     * When you apply `builtins.toString` to a path value representing
     * a path in the Nix store (as is the case with flake inputs),
     * historically you got a string without context
     * (e.g. `/nix/store/...-source`). This is broken, since it allows
     * you to pass a store path to a derivation/toFile without a
     * proper store reference. This is especially a problem with lazy
     * trees, since the store path is a virtual path that doesn't
     * exist.
     *
     * For backwards compatibility, and to warn users about this
     * unsafe use of `toString`, we keep track of such strings as a
     * special type of context.
     */
    struct Path
    {
        StorePath storePath;

        GENERATE_CMP(Path, me->storePath);
    };

    using Raw = std::variant<Opaque, DrvDeep, Built, Path>;

    Raw raw;

    GENERATE_CMP(NixStringContextElem, me->raw);

    MAKE_WRAPPER_CONSTRUCTOR(NixStringContextElem);

    /**
     * Decode a context string, one of:
     * - `<path>`
     * - `=<path>`
     * - `!<name>!<path>`
     *
     * @param xpSettings Stop-gap to avoid globals during unit tests.
     */
    static NixStringContextElem
    parse(std::string_view s, const ExperimentalFeatureSettings & xpSettings = experimentalFeatureSettings);
    std::string to_string() const;

    /**
     * Render for use in error messages and other user-facing output.
     *
     * Uses store paths and `DerivedPath` syntax, unlike `to_string()`
     * which uses the internal encoding.
     */
    std::string display(const StoreDirConfig & store) const;
};

/**
 * A set of `NixStringContextElem`. Those that come from values are only
 * parsed when somebody looks at them, so not even that is thread-safe.
 *
 * @todo This should be renamed to `StringContextBuilder`.
 *
 * @see NixStringContextElem for explanation why.
 */
class NixStringContext
{
    using Elems = std::set<NixStringContextElem>;

    mutable Elems elems;

    /**
     * Elements that have not been parsed yet, as they are encoded in
     * values, each after its size.
     */
    mutable std::string encoded;

    /**
     * There may be repeated ones in `encoded`, so don't let it grow.
     */
    static constexpr size_t maxEncodedSize = 16 * 1024;

    void parse() const;

    const Elems & parsed() const
    {
        if (!encoded.empty())
            parse();
        return elems;
    }

public:
    using value_type = Elems::value_type;
    using const_iterator = Elems::const_iterator;
    using iterator = const_iterator;

    NixStringContext() = default;

    NixStringContext(std::initializer_list<NixStringContextElem> elems)
        : elems(elems)
    {
    }

    const_iterator begin() const
    {
        return parsed().begin();
    }

    const_iterator end() const
    {
        return parsed().end();
    }

    size_t size() const
    {
        return parsed().size();
    }

    bool empty() const
    {
        return encoded.empty() && elems.empty();
    }

    bool contains(const NixStringContextElem & elem) const
    {
        return parsed().contains(elem);
    }

    bool operator==(const NixStringContext & other) const
    {
        return parsed() == other.parsed();
    }

    void insert(NixStringContextElem elem)
    {
        elems.insert(std::move(elem));
    }

    void emplace(auto &&... args)
    {
        elems.emplace(std::forward<decltype(args)>(args)...);
    }

    /**
     * Insert an element in the form that `NixStringContextElem::parse()`
     * accepts. It must be valid.
     */
    void insertEncoded(std::string_view elem);

    /**
     * Call a function with each element in its encoded form, without
     * parsing any. There may be repeated ones, and the order depends on
     * how they were inserted.
     */
    void forEachEncoded(fun<void(std::string_view)> f) const;

    /**
     * The encoded form of the only element, if that is known without
     * parsing any.
     */
    std::optional<std::string_view> singleEncoded() const;
};

/**
 * Returns false if `context` has no elements other than
 * `NixStringContextElem::Path`.
 */
bool hasContext(const NixStringContext & context);

} // namespace nix
