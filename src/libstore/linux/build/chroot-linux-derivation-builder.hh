#pragma once

#include "chroot-derivation-builder.hh"
#include "linux-derivation-builder.hh"

namespace nix {

struct ChrootLinuxDerivationBuilder : ChrootDerivationBuilder, LinuxDerivationBuilder
{
    /**
     * Pipe for synchronising updates to the builder namespaces.
     */
    Pipe userNamespaceSync;

    /**
     * The mount namespace and user namespace of the builder, used to add additional
     * paths to the sandbox as a result of recursive Nix calls.
     */
    AutoCloseFD sandboxMountNamespace;
    AutoCloseFD sandboxUserNamespace;

    /**
     * On Linux, whether we're doing the build in its own user
     * namespace.
     */
    bool usingUserNamespace = true;

    /**
     * The cgroup of the builder, if any.
     */
    std::optional<std::filesystem::path> cgroup;

    enum struct InputMount : uint8_t {
        New,
        /**
         * There already is something to mount it on.
         */
        HasMountPoint,
        Skip,
    };

    /**
     * How to mount each of the `inputPaths`, in the same order. There can
     * be thousands of them, so they are not in `pathsInChroot`.
     */
    std::vector<InputMount> inputMounts;

    /**
     * Has the inputs of a previous build mounted on their mount points.
     * See `MountPoints::mounts`.
     */
    AutoCloseFD spareMounts;

    /**
     * For getting a copy of our mounts from the child.
     */
    AutoCloseFD mountsReceiver, mountsSender;

    /**
     * Use the mount points of a previous build.
     */
    void reuseMountPoints();

    /**
     * Whether a later build may use our mount points.
     */
    bool canKeepMountPoints();

    /**
     * Whether that is possible for the mounts on them, too.
     */
    bool canKeepMounts();

    ChrootLinuxDerivationBuilder(
        std::shared_ptr<BuildingStore> store,
        std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
        DerivationBuilderParams params)
        : UnixDerivationBuilderImpl{store, miscMethods, params}
        , ChrootDerivationBuilder{store, miscMethods, params}
        , LinuxDerivationBuilder{store, miscMethods, params}
    {
    }

    uid_t sandboxUid();

    gid_t sandboxGid() override;

    std::unique_ptr<UserLock> getBuildUser() override;

    void prepareUser() override;

    void addInputsToSandbox() override;

    void prepareSandbox() override;

    void startChild() override;

    void enterChroot() override;

    /**
     * @param haveMounts Whether `spareMounts` are on the store directory.
     */
    void bindInputs(Descriptor chrootRootDirFd, bool haveMounts);

    void setUser() override;

    BuilderExit unprepareBuild() override;

    void cleanupBuild(bool force) override;

    void killSandbox(bool getStats) override;

    void addDependencyImpl(const StorePath & path) override;

    ActiveBuild getActiveBuild() override;
};

} // namespace nix
