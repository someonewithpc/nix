#pragma once
///@file

#include "nix/store/derivation/masked.hh"
#include "nix/store/parsed-derivations.hh"

#include <unordered_map>
#include <vector>

namespace nix::derivation {

/**
 * The input-addressed derivations an evaluation instantiated, by
 * everything their ATerm is a function of, so that a second one with
 * the same ATerm skips the rendering and hashing that would give the
 * same results
 */
struct Repeats
{
    struct Entry
    {
        std::vector<StorePath> outputs;
        StorePath path;
        masked::MaskedHash hash;

        /**
         * Set by the caller once it has written the ATerm to the store
         */
        bool written = false;
    };

    /**
     * Keyed by the hash with outputs and inputs masked, the store
     * directory, the name and the input derivations with their outputs
     */
    std::unordered_map<std::string, Entry> entries;
};

/**
 * What `derivationStrict` needs from a derivation it built.
 */
struct Instantiated
{
    StorePath path;

    StorePathSet references;

    /**
     * The ATerm, when asked for.
     */
    std::string contents;

    /**
     * What `masked::hashInput` gives for the derivation.
     */
    masked::MaskedHash hash;

    /**
     * The derivation's entry in `Repeats`, if it has one
     */
    Repeats::Entry * repeat = nullptr;

    /**
     * Whether `repeat` gave the results, in which case `references` and
     * `contents` are empty
     */
    bool reused = false;
};

/**
 * Does what `fillInOutputPaths` (if `fillIn`), then `computeStorePath`,
 * then `masked::hashInput` do, with the same results and errors in the
 * same order. The parts the ATerms behind them share are rendered once,
 * and only the one written to the store is ever built as a string.
 *
 * @param drv With `fillIn`, every output is `Deferred` and has an empty
 * env var of its name, and the output paths are filled in
 *
 * @param structuredAttrs In place of `drv.structuredAttrs`, which must be
 * unset when this is given
 *
 * @param wantContents Whether to return the ATerm. A derivation found in
 * `repeats` comes back without it only if its entry is `written`
 *
 * @param repeats Where to look up and record input-addressed derivations
 */
Instantiated instantiate(
    Store & store,
    Full & drv,
    const StructuredAttrsText * structuredAttrs,
    bool fillIn,
    bool wantContents,
    Repeats * repeats = nullptr);

} // namespace nix::derivation
