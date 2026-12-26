#pragma once
///@file

#include "nix/store/path.hh"

#include <filesystem>

namespace nix {

/**
 * The store directory of a finished sandbox, which still has the
 * directories that its inputs were mounted on. Making and deleting
 * thousands of them takes longer than mounting.
 */
struct MountPoints
{
    /**
     * Has the store directory in it, which other users must not be able
     * to open: the next build will use it. So this one is private.
     */
    std::filesystem::path dir;

    std::filesystem::path storeDir() const
    {
        return dir / "store";
    }

    StorePathSet names;
};

} // namespace nix
