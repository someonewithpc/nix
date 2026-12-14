#include "nix/expr/attr-set.hh"
#include "nix/expr/eval-inline.hh"

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

namespace nix {

const constinit Bindings Bindings::emptyBindings;

/* Allocate a new array of attributes for an attribute set with a specific
   capacity. The space is implicitly reserved after the Bindings
   structure. */
Bindings * EvalMemory::allocBindings(size_t capacity)
{
    if (capacity == 0)
        /* Swear that we are not going to modify this. */
        return const_cast<Bindings *>(&Bindings::emptyBindings);
    if (capacity > std::numeric_limits<Bindings::size_type>::max())
        throw Error("attribute set of size %d is too big", capacity);
    stats.nrAttrsets++;
    stats.nrAttrsInAttrsets += capacity;
    return new (allocBytes<Attr, sizeof(Bindings)>(capacity)) Bindings();
}

Value & BindingsBuilder::alloc(Symbol name, PosIdx pos)
{
    auto value = mem.get().allocValue();
    bindings->push_back(Attr(name, value, pos));
    return *value;
}

Value & BindingsBuilder::alloc(std::string_view name, PosIdx pos)
{
    return alloc(symbols.get().create(name), pos);
}

namespace {

/**
 * Walks two sorted runs as one, taking `hi`'s attribute where both have a
 * name
 */
class RunPair
{
    std::span<const Attr> hi, lo;

public:
    RunPair(std::span<const Attr> hi, std::span<const Attr> lo)
        : hi(hi)
        , lo(lo)
    {
    }

    class iterator
    {
        const Attr *hi, *hiEnd, *lo, *loEnd;
        const Attr * current = nullptr;
        bool fromHi = false;

        void pick() noexcept
        {
            fromHi = hi != hiEnd && (lo == loEnd || hi->name <= lo->name);
            current = fromHi ? hi : lo != loEnd ? lo : nullptr;
        }

    public:
        iterator() noexcept {}

        iterator(std::span<const Attr> hi, std::span<const Attr> lo) noexcept
            : hi(hi.data())
            , hiEnd(hi.data() + hi.size())
            , lo(lo.data())
            , loEnd(lo.data() + lo.size())
        {
            pick();
        }

        const Attr & operator*() const noexcept
        {
            return *current;
        }

        const Attr * operator->() const noexcept
        {
            return current;
        }

        iterator & operator++() noexcept
        {
            if (fromHi) {
                if (lo != loEnd && lo->name == hi->name)
                    ++lo;
                ++hi;
            } else
                ++lo;
            pick();
            return *this;
        }

        bool operator==(const iterator & rhs) const noexcept
        {
            return current == rhs.current;
        }
    };

    iterator begin() const noexcept
    {
        return iterator(hi, lo);
    }

    iterator end() const noexcept
    {
        return iterator();
    }
};

std::vector<Attr> upperLayers(const Bindings & b)
{
    std::vector<Attr> res;
    res.reserve(b.upperLayersSize());
    std::copy(b.beginUpperLayers(), b.end(), std::back_inserter(res));
    return res;
}

/**
 * Calls `f` with a range over `b`. A layered set becomes its upper layers
 * merged into one run, walked together with the bottom layer
 */
template<typename F>
void withRuns(const Bindings & b, F && f)
{
    if (!b.isLayered()) {
        f(b.flatAttrs());
        return;
    }
    auto upper = upperLayers(b);
    f(RunPair(upper, b.bottomLayer()));
}

/**
 * Calls `out` for each attribute of `lo // hi`, in order
 */
template<typename Lo, typename Hi, typename Out>
void mergeRuns(const Lo & lo, const Hi & hi, Out && out)
{
    auto i = lo.begin(), end1 = lo.end();
    auto j = hi.begin(), end2 = hi.end();

    while (i != end1 && j != end2) {
        if (i->name == j->name) {
            out(*j);
            ++i;
            ++j;
        } else if (i->name < j->name) {
            out(*i);
            ++i;
        } else {
            out(*j);
            ++j;
        }
    }

    for (; i != end1; ++i)
        out(*i);

    for (; j != end2; ++j)
        out(*j);
}

/**
 * The first attribute in `[first, last)` whose name is not less than
 * `name`, searched from the front with growing steps
 */
const Attr * gallop(const Attr * first, const Attr * last, Symbol name)
{
    size_t step = 1, n = last - first;
    while (step < n && first[step].name < name) {
        first += step;
        n -= step;
        step <<= 1;
    }
    return std::lower_bound(first, first + std::min(step, n), Attr{name, nullptr});
}

/**
 * When one side of `//` has a bottom layer this many times larger than the
 * rest, copy that layer in runs between the names the rest changes
 */
constexpr size_t skewFactor = 8;

} // namespace

void BindingsBuilder::insertUpdate(const Bindings & b1, const Bindings & b2)
{
    auto base1 = b1.bottomLayer(), base2 = b2.bottomLayer();

    /* `patch` is sorted and wins over `base` on equal names */
    auto insertPatched = [&](std::span<const Attr> base, std::span<const Attr> patch) {
        auto i = base.data(), end = base.data() + base.size();
        for (auto & p : patch) {
            auto k = gallop(i, end, p.name);
            append({i, k});
            i = k;
            if (i != end && i->name == p.name)
                ++i;
            push_back(p);
        }
        append({i, end});
    };

    std::vector<Attr> patch;
    auto pushPatch = [&](const Attr & a) { patch.push_back(a); };

    if (base1.size() >= skewFactor * (b1.upperLayersSize() + b2.size())) {
        /* b1 // b2 = base1 // (upper1 // b2) */
        if (!b1.isLayered() && !b2.isLayered()) {
            insertPatched(base1, b2.flatAttrs());
            return;
        }
        auto upper1 = upperLayers(b1);
        patch.reserve(upper1.size() + b2.size());
        withRuns(b2, [&](const auto & r2) { mergeRuns(std::span<const Attr>(upper1), r2, pushPatch); });
        insertPatched(base1, patch);
    } else if (base2.size() >= skewFactor * (b1.size() + b2.upperLayersSize())) {
        /* b1 // b2 = base2 // ((b1 without the names in base2) // upper2) */
        std::vector<Attr> rest1;
        rest1.reserve(b1.size());
        auto k = base2.data(), end = base2.data() + base2.size();
        for (auto & a : b1) {
            k = gallop(k, end, a.name);
            if (k == end || k->name != a.name)
                rest1.push_back(a);
        }
        auto upper2 = upperLayers(b2);
        patch.reserve(rest1.size() + upper2.size());
        mergeRuns(std::span<const Attr>(rest1), std::span<const Attr>(upper2), pushPatch);
        insertPatched(base2, patch);
    } else
        withRuns(b1, [&](const auto & r1) {
            withRuns(b2, [&](const auto & r2) { mergeRuns(r1, r2, [&](const Attr & a) { push_back(a); }); });
        });
}

void Bindings::sort()
{
    std::sort(attrs, attrs + numAttrs);
}

Value & Value::mkAttrs(BindingsBuilder & bindings)
{
    mkAttrs(bindings.finish());
    return *this;
}

/* The order depends only on the set of names, and derivations and
   other sets built by the same code repeat theirs, so remember the
   permutation for each list of symbol ids */
namespace {

struct LexOrderEntry
{
    uint64_t symtab = 0;
    std::vector<uint32_t> ids;
    std::vector<uint32_t> perm;
};

} // namespace

std::vector<const Attr *> Bindings::lexicographicOrder(const SymbolTable & symbols) const
{
    std::vector<const Attr *> attrs;
    attrs.reserve(size());
    for (auto & a : *this)
        attrs.push_back(&a);

    uint64_t h = 0xcbf29ce484222325;
    for (auto a : attrs) {
        h ^= a->name.getId();
        h *= 0x100000001b3;
    }
    thread_local std::vector<LexOrderEntry> cache(1024);
    auto & entry = cache[(h ^ (h >> 29)) & 1023];
    bool hit = entry.symtab == symbols.serial && entry.ids.size() == attrs.size()
               && std::equal(attrs.begin(), attrs.end(), entry.ids.begin(), [](const Attr * a, uint32_t id) {
                      return a->name.getId() == id;
                  });

    if (!hit) {
        /* Names compare as their first eight bytes, zero-padded, before
           they compare in full */
        struct Key
        {
            uint64_t prefix;
            std::string_view name;
            uint32_t index;
        };

        std::vector<Key> keys;
        keys.reserve(attrs.size());
        for (uint32_t n = 0; n < attrs.size(); ++n) {
            std::string_view name = symbols[attrs[n]->name];
            uint64_t prefix = 0;
            memcpy(&prefix, name.data(), std::min<size_t>(sizeof prefix, name.size()));
            if constexpr (std::endian::native == std::endian::little)
                prefix = std::byteswap(prefix);
            keys.push_back({prefix, name, n});
        }
        std::ranges::sort(keys, [](const Key & a, const Key & b) {
            if (a.prefix != b.prefix)
                return a.prefix < b.prefix;
            return a.name < b.name;
        });

        entry.symtab = symbols.serial;
        entry.ids.clear();
        for (auto a : attrs)
            entry.ids.push_back(a->name.getId());
        entry.perm.clear();
        for (auto & k : keys)
            entry.perm.push_back(k.index);
    }

    std::vector<const Attr *> res;
    res.reserve(attrs.size());
    for (auto n : entry.perm)
        res.push_back(attrs[n]);
    return res;
}

} // namespace nix
