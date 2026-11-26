#include "nix/store/derivation/instantiate.hh"
#include "nix/store/derivation/aterm.hh"
#include "nix/store/derivation-options.hh"
#include "nix/store/store-api.hh"
#include "nix/util/hash.hh"

namespace nix::derivation {

static void appendField(std::string & key, std::string_view field)
{
    uint32_t size = field.size();
    key.append(reinterpret_cast<const char *>(&size), sizeof size);
    key.append(field);
}

/**
 * The masked hash covers the ATerm but for the input derivations, which
 * it has by their masked hashes, and the outputs, which follow from it
 * and the name
 */
static std::string
repeatKey(const Store & store, const Full & drv, const FullInputs & inputs, const Hash & maskedHash)
{
    std::string key;
    key.reserve(64 + drv.name.size() + inputs.drvs.map.size() * 80);
    key.append(reinterpret_cast<const char *>(maskedHash.hash), maskedHash.hashSize);
    appendField(key, store.storeDir);
    appendField(key, drv.name);
    for (auto & [drvPath, node] : inputs.drvs.map) {
        appendField(key, drvPath.to_string());
        appendField(key, {});
        for (auto & output : node.value)
            appendField(key, output);
    }
    return key;
}

Instantiated instantiate(
    Store & store,
    Full & drv,
    const StructuredAttrsText * structuredAttrs,
    bool fillIn,
    bool wantContents,
    Repeats * repeats)
{
    assert(!(structuredAttrs && drv.structuredAttrs));

    auto inputs = FullInputs::fromSet(drv.inputs);
    auto readDerivation = readInvalid(store);

    std::optional<masked::HashInputs::DrvMap> maskedInputs;

    if (fillIn) {
        /* The checks of `processDerivationOutputPaths`, in its order. */
        auto * options = structuredAttrs ? &structuredAttrs->options : get(drv.structuredAttrs);
        bool rpcOutputs = derivationOptionsFromStructuredAttrs(store, drv.inputs, drv.env, options, false)
                              .requiredSystemFeatures.count(std::string{drvFeatureBuilderRpcV0})
                          != 0;

        auto drvType = type(drv);

        if (rpcOutputs && std::holds_alternative<Type::InputAddressed>(drvType.raw))
            throw Error(
                "derivation uses the '%s' feature, which may only be used with content-addressing derivations",
                drvFeatureBuilderRpcV0);

        for (auto & [outputName, output] : drv.outputs) {
            assert(std::holds_alternative<Output::Deferred>(output.raw));
            assert(getOr(drv.env, outputName, "x") == "");
        }

        maskedInputs = masked::maskInputs(store, readDerivation, inputs, drv.name);
    }

    std::string key;
    Repeats::Entry * repeat = nullptr;
    std::string outputsMasked;

    std::optional<std::string_view> json;
    std::string jsonFromDrv;
    if (structuredAttrs) {
        StructuredAttrs::checkKeyNotInUse(drv.env);
        structuredAttrs->json.check();
        json = structuredAttrs->json.text();
    } else if (drv.structuredAttrs) {
        StructuredAttrs::checkKeyNotInUse(drv.env);
        jsonFromDrv = drv.structuredAttrs->unparse().second;
        json = jsonFromDrv;
    }

    auto tail = unparseTail(store, drv, inputs.srcs, json, fillIn);

    auto envValue = [&](std::string_view name) -> std::string_view { return drv.env.find(std::string{name})->second; };

    if (fillIn && maskedInputs) {
        HashSink sink{HashAlgorithm::SHA256};
        outputsMasked = unparseMaskedHead(store, drv, *maskedInputs, /*maskOutputs=*/true);
        sink(outputsMasked);
        tail.write(sink, [](std::string_view) { return std::string_view{}; });
        auto drvHash = sink.finish().hash;

        if (repeats) {
            key = repeatKey(store, drv, inputs, drvHash);
            if (auto i = repeats->entries.find(key); i != repeats->entries.end()) {
                repeat = &i->second;
                if (!wantContents || repeat->written) {
                    auto outPath = repeat->outputs.begin();
                    for (auto & [outputName, output] : drv.outputs) {
                        output = Output::InputAddressed{.path = *outPath};
                        drv.env.insert_or_assign(outputName, store.printStorePath(*outPath));
                        ++outPath;
                    }
                    return Instantiated{
                        .path = repeat->path,
                        .hash = repeat->hash,
                        .repeat = repeat,
                        .reused = true,
                    };
                }
            }
        }

        for (auto & [outputName, output] : drv.outputs) {
            auto outPath = store.makeOutputPath(outputName, drvHash, drv.name);
            output = Output::InputAddressed{.path = outPath};
            drv.env.insert_or_assign(outputName, store.printStorePath(outPath));
        }
    }

    Instantiated res{
        .path = StorePath::dummy,
        .hash = masked::MaskedHash::DeferredDrv{},
    };

    for (auto & input : drv.inputs)
        res.references.insert(input.getBaseStorePath());

    auto head = unparseHead(store, drv, inputs);

    auto inputAddressed = [&] {
        return std::ranges::all_of(
            drv.outputs, [](auto & o) { return std::holds_alternative<Output::InputAddressed>(o.second.raw); });
    };

    /* The stored ATerm and the one for dependents differ in the head
       only, and hash faster together */
    std::optional<Hash> maskedHash;
    Hash hash(HashAlgorithm::SHA256);
    if (maskedInputs && !type(drv).isFixed() && inputAddressed()) {
        auto maskedHead = outputsMasked.empty() ? unparseMaskedHead(store, drv, *maskedInputs, /*maskOutputs=*/false)
                                                : unparseMaskedHeadFrom(store, drv, outputsMasked);
        StringSink sink;
        sink.s.reserve(head.size() + tail.text.size() + 1024);
        if (wantContents)
            sink(head);
        tail.write(sink, envValue);
        std::string_view filledTail = sink.s;
        if (wantContents) {
            res.contents = std::move(sink.s);
            filledTail = std::string_view{res.contents}.substr(head.size());
        }
        auto hashes = hashStringsSHA256({head, filledTail}, {maskedHead, filledTail});
        hash = hashes[0];
        maskedHash = hashes[1];
    } else if (wantContents) {
        StringSink sink;
        sink.s.reserve(head.size() + tail.text.size() + 1024);
        sink(head);
        tail.write(sink, envValue);
        res.contents = std::move(sink.s);
        hash = hashString(HashAlgorithm::SHA256, res.contents);
    } else {
        HashSink sink{HashAlgorithm::SHA256};
        sink(head);
        tail.write(sink, envValue);
        hash = sink.finish().hash;
    }
    res.path = store.makeFixedOutputPathFromCA(
        std::string(drv.name) + drvExtension, TextInfo{.hash = hash, .references = res.references});

    /* As `masked::hashInput`, which would render the input-masked ATerm
       from scratch. */
    if (maskedHash)
        res.hash = *maskedHash;
    else if (type(drv).isFixed())
        res.hash = masked::hashInput(store, readDerivation, drv);
    else if (inputAddressed()) {
        if (!maskedInputs)
            maskedInputs = masked::maskInputs(store, readDerivation, inputs, drv.name);
        if (maskedInputs) {
            HashSink sink{HashAlgorithm::SHA256};
            sink(unparseMaskedHead(store, drv, *maskedInputs, /*maskOutputs=*/false));
            tail.write(sink, envValue);
            res.hash = sink.finish().hash;
        }
    }

    if (!key.empty() && !repeat) {
        Repeats::Entry entry{.path = res.path, .hash = res.hash};
        for (auto & [outputName, output] : drv.outputs)
            entry.outputs.push_back(std::get<Output::InputAddressed>(output.raw).path);
        repeat = &repeats->entries.emplace(std::move(key), std::move(entry)).first->second;
    }
    res.repeat = repeat;

    return res;
}

} // namespace nix::derivation
