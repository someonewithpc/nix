#pragma once
///@file

namespace nix {

/**
 * Register a function that loads a library nix calls through stubs that
 * load it on first use. The stubs' static initialisers call this
 */
void registerLazyLibrary(void (*load)());

/**
 * Load the libraries registered with `registerLazyLibrary()`. A child
 * that can't see the store, such as a build in a sandbox, can't load
 * them itself, so call this before starting one
 */
void loadLazyLibraries();

} // namespace nix
