#include "nix/util/lazy-libraries.hh"

#include <vector>

namespace nix {

static std::vector<void (*)()> & lazyLibraries()
{
    static std::vector<void (*)()> loaders;
    return loaders;
}

void registerLazyLibrary(void (*load)())
{
    lazyLibraries().push_back(load);
}

void loadLazyLibraries()
{
    for (auto load : lazyLibraries())
        load();
}

} // namespace nix
