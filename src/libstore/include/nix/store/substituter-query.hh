#pragma once
///@file

#include "nix/store/store-api.hh"
#include "nix/util/callback.hh"

namespace nix {

/**
 * Asks substituters for the info of a path. `next()` returns their
 * answers one by one in the given order, but the remaining HTTP caches
 * are asked at the same time once one of them doesn't have the path or
 * is slow.
 */
class SubstituterQuery
{
    struct Impl;
    ref<Impl> impl;

public:
    SubstituterQuery();
    SubstituterQuery(const SubstituterQuery &) = delete;
    ~SubstituterQuery();

    /**
     * @param path What `sub` calls the path.
     */
    void add(ref<Store> sub, StorePath path);

    bool empty() const;

    /**
     * The substituter that `next()` is going to return the answer of,
     * and the path there.
     */
    std::pair<ref<Store>, StorePath> front() const;

    /**
     * Get the answer of the next substituter. Must not be called again
     * before that has happened.
     */
    void next(Callback<ref<const ValidPathInfo>> callback) noexcept;
};

} // namespace nix
