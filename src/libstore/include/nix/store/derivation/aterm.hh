#pragma once
///@file

#include "nix/store/derivations.hh"
#include "nix/store/derivation/full-inputs.hh"
#include "nix/store/derivation/masked.hh"

namespace nix {

struct Source;
struct Sink;

namespace derivation {

/**
 * Whether the store directory may contain characters that the ATerm
 * format escapes --- in practice the `\` of a Windows store directory
 * such as `C:\ProgramData\nix\store`.
 *
 * We could always enable it, as escape sequences should only be allowed
 * to be used when needed, but out of an abundance of caution we make
 * it a flag instead.
 */
inline constexpr bool defaultSupportWindowsStoreDir =
#ifdef _WIN32
    true
#else
    false
#endif
    ;

/**
 * Print a derivation.
 */
template<typename Out>
std::string unparse(
    const Derivation<std::set<SingleDerivedPath>, Out> & drv,
    const StoreDirConfig & store,
    bool supportWindowsStoreDir = defaultSupportWindowsStoreDir);

extern template std::string unparse(const Full & drv, const StoreDirConfig & store, bool supportWindowsStoreDir);
extern template std::string
unparse(const FullDeferred & drv, const StoreDirConfig & store, bool supportWindowsStoreDir);
extern template std::string
unparse(const FullInputAddressed & drv, const StoreDirConfig & store, bool supportWindowsStoreDir);

/**
 * The derivation shapes `unparse` below can print: with the inputs
 * already flattened (`FullInputs`), or with them replaced by their
 * masked hashes (`masked::HashInputs`), which is the form whose hash is
 * an input address.
 *
 * @note This is a named concept rather than a `requires` clause written
 * out at each declaration because two atomic constraints are only
 * identical when formed from the *same appearance* of an expression;
 * spelling the same condition twice would declare two distinct
 * overloads.
 */
template<typename Inputs, typename Out>
concept RenderableDerivation =
    // Regular `FullInputs` case takes the `Output` variant, or either of
    // the input-addressing alternatives on their own
    (std::is_same_v<Inputs, FullInputs>
     && (std::is_same_v<Out, Output> || std::is_same_v<Out, Output::InputAddressed>
         || std::is_same_v<Out, Output::Deferred>) )
    // Masked hash is only for input addressing, with masked (`Deferred`) or unmasked (`InputAddressed`) outputs
    || (std::is_same_v<Inputs, masked::HashInputs>
        && (std::is_same_v<Out, Output::InputAddressed> || std::is_same_v<Out, Output::Deferred>) );

/**
 * Print a derivation in one of the intermediate forms.
 *
 * The `masked::HashInputs` cases are not round-trippable: `parse` cannot
 * read them back, as their input derivations are named by hash rather
 * than by store path.
 */
template<typename Inputs, typename Out>
    requires RenderableDerivation<Inputs, Out>
std::string unparse(
    const Derivation<Inputs, Out> & drv,
    const StoreDirConfig & store,
    bool supportWindowsStoreDir = defaultSupportWindowsStoreDir);

/**
 * Prints a derivation more than once, with other output paths or other
 * names for its input derivations, but renders only once what stays the
 * same.
 *
 * After the first use only the output paths may change: those in
 * `outputs`, and the values of the environment variables that are named
 * after an output. The inputs must not change at all.
 */
class Renderer
{
    const Full & drv;
    const StoreDirConfig & store;
    const bool supportWindowsStoreDir;

    /**
     * Everything after the input derivations, without the values of the
     * variables that are named after an output.
     */
    std::string rest;

    struct Gap
    {
        size_t pos;
        const std::string & value;
    };

    /**
     * Where these values belong, in ascending order.
     */
    std::vector<Gap> gaps;

    void render(auto && sink, const auto & inputDrvs, bool dynDrvDep, bool maskOutputs);

public:
    /**
     * `drv.inputs`, by derivation.
     */
    const FullInputs inputs;

    /**
     * Refers to `drv` and `store`, does not copy them.
     */
    Renderer(
        const Full & drv, const StoreDirConfig & store, bool supportWindowsStoreDir = defaultSupportWindowsStoreDir);

    /**
     * The same as `unparse(drv, store)`.
     */
    std::string unparse();

    void unparse(Sink & sink);

    /**
     * The same as `masked::hashDerivation` of the derivation with
     * `inputDrvs` in place of its input derivations and, if
     * `maskOutputs` is set, without its output paths.
     */
    Hash hashMasked(const masked::HashInputs::DrvMap & inputDrvs, bool maskOutputs);
};

/**
 * Read a derivation from a file.
 */
Full parse(
    const StoreDirConfig & store,
    std::string && s,
    std::string_view name,
    bool supportWindowsStoreDir = defaultSupportWindowsStoreDir,
    const ExperimentalFeatureSettings & xpSettings = experimentalFeatureSettings);

Source & read(Source & in, const StoreDirConfig & store, Basic & drv, std::string_view name);
void write(Sink & out, const StoreDirConfig & store, const Basic & drv);

} // namespace derivation

} // namespace nix
