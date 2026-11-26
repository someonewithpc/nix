#pragma once

#include "chroot-derivation-builder.hh"
#include "linux-derivation-builder.hh"

#include <boost/unordered/unordered_flat_set.hpp>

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

    /**
     * Names in the chroot's store of the non-optional store paths in
     * `pathsInChroot` bound from the real store under the same name.
     * Directories among them may be kept for the next build
     */
    boost::unordered_flat_set<std::string> storeStubNames;

    /**
     * Directories in the chroot's store kept from an earlier build, all
     * of them in `storeStubNames`
     */
    boost::unordered_flat_set<std::string> reusedStubs;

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

    void prepareSandbox() override;

    /**
     * Whether the chroot's store directories may be kept for the next
     * build: only when the builder can change neither them nor the
     * directory that holds them
     */
    bool canReuseStubs();

    /**
     * Take the stub directories of an earlier build that best match this
     * one and swap them in as the chroot's store
     */
    void reuseStubs();

    void keepChroot() override;

    void startChild() override;

    void enterChroot() override;

    void setUser() override;

    BuilderExit unprepareBuild() override;

    void killSandbox(bool getStats) override;

    void addDependencyImpl(const StorePath & path) override;
};

} // namespace nix
