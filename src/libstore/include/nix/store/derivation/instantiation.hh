#pragma once
///@file

#include "nix/store/derivation/aterm.hh"
#include "nix/store/derivation/masked.hh"

namespace nix {

class Store;

namespace derivation {

/**
 * Does the same as `fillInOutputPaths`, `unparse` and
 * `masked::hashInput`, but shares the work that they have in common.
 *
 * The environment of the derivation must already have a variable for
 * each output whose path is to be filled in. After the first use only
 * `fillInOutputPaths` may change the derivation, its inputs must not
 * change at all.
 */
class Instantiation
{
    Full & drv;
    Store & store;
    Renderer renderer;

    /**
     * What `maskInputDrvs` returned, once it was needed.
     */
    std::optional<std::optional<masked::HashInputs::DrvMap>> maskedInputDrvs;

    std::optional<Hash> hashMasked(bool maskOutputs);

public:
    /**
     * Refers to `drv` and `store`, does not copy them.
     */
    Instantiation(Full & drv, Store & store);

    void fillInOutputPaths();

    std::string unparse();

    void unparse(Sink & sink);

    masked::MaskedHash hashInput();
};

} // namespace derivation

} // namespace nix
