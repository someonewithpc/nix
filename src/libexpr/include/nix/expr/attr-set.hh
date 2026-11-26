#pragma once
///@file

#include "nix/expr/nixexpr.hh"
#include "nix/expr/symbol-table.hh"

#include <boost/iterator/function_output_iterator.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <ranges>
#include <optional>
#include <span>

namespace nix {

class EvalMemory;
struct Value;

/**
 * Map one attribute name to its value.
 */
struct Attr
{
    /* the placement of `name` and `pos` in this struct is important.
       both of them are uint32 wrappers, they are next to each other
       to make sure that Attr has no padding on 64 bit machines. that
       way we keep Attr size at two words with no wasted space. */
    Symbol name;
    PosIdx pos;
    Value * value = nullptr;

    Attr(Symbol name, Value * value, PosIdx pos = noPos)
        : name(name)
        , pos(pos)
        , value(value)
    {
    }

    constexpr Attr() {}

    auto operator<=>(const Attr & a) const
    {
        return name <=> a.name;
    }
};

static_assert(
    sizeof(Attr) == 2 * sizeof(uint32_t) + sizeof(Value *),
    "performance of the evaluator is highly sensitive to the size of Attr. "
    "avoid introducing any padding into Attr if at all possible, and do not "
    "introduce new fields that need not be present for almost every instance.");

/**
 * Bindings contains all the attributes of an attribute set. It is defined
 * by its size and its capacity, the capacity being the number of Attr
 * elements allocated after this structure, while the size corresponds to
 * the number of elements already inserted in this structure.
 *
 * Bindings can be efficiently `//`-composed into an intrusive linked list of "layers"
 * that saves on copies and allocations. Each lookup (@see Bindings::get) traverses
 * this linked list until a matching attribute is found (thus overlays earlier in
 * the list take precedence). For iteration over the whole Bindings, an on-the-fly
 * k-way merge is performed by Bindings::iterator class.
 */
class Bindings
{
public:
    using size_type = uint32_t;

    PosIdx pos;

    /**
     * An instance of bindings objects with 0 attributes.
     * This object must never be modified.
     */
    static const constinit Bindings emptyBindings;

private:
    /**
     * Number of attributes in the attrs FAM (Flexible Array Member).
     */
    size_type numAttrs = 0;

    /**
     * Number of attributes with unique names in the layer chain.
     *
     * This is the *real* user-facing size of bindings, whereas @ref numAttrs is
     * an implementation detail of the data structure.
     */
    size_type numAttrsInChain = 0;

    /**
     * Length of the layers list.
     */
    uint32_t numLayers = 1;

    /**
     * Bindings that this attrset is "layered" on top of.
     */
    const Bindings * baseLayer = nullptr;

    /**
     * Flexible array member of attributes.
     */
    Attr attrs[0];

    constexpr Bindings() = default;
    Bindings(const Bindings &) = delete;
    Bindings(Bindings &&) = delete;
    Bindings & operator=(const Bindings &) = delete;
    Bindings & operator=(Bindings &&) = delete;

    ~Bindings() = default;

    friend class BindingsBuilder;

    /**
     * Maximum length of the Bindings layer chains.
     */
    static constexpr unsigned maxLayers = 8;

public:
    size_type size() const
    {
        return numAttrsInChain;
    }

    bool empty() const
    {
        return size() == 0;
    }

    /**
     * Walks a set with one layer as a pointer range. For a layered set it
     * merges the layers on the fly: at each step it yields the smallest name
     * among the layers, from the topmost layer that has it, then skips that
     * name in every layer
     */
    class iterator
    {
    public:
        using value_type = Attr;
        using pointer = const value_type *;
        using reference = const value_type &;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;

        friend class Bindings;

    private:
        struct Cursor
        {
            pointer current;
            pointer end;
        };

        pointer current = nullptr;

        /**
         * End of the range for a set with one layer
         */
        pointer rangeEnd = nullptr;

        /**
         * Number of layers left to merge, topmost first. Zero for a set with
         * one layer
         */
        uint32_t numCursors = 0;

        union
        {
            Cursor cursors[maxLayers];
        };

        void pickSmallest() noexcept
        {
            if (numCursors == 0) {
                current = nullptr;
                return;
            }
            pointer best = cursors[0].current;
            for (uint32_t i = 1; i < numCursors; ++i)
                if (cursors[i].current->name < best->name)
                    best = cursors[i].current;
            current = best;
        }

        explicit iterator(const Bindings & attrs, bool withBottom = true) noexcept
        {
            if (!attrs.baseLayer) [[likely]] {
                if (withBottom && attrs.numAttrs != 0) {
                    current = attrs.attrs;
                    rangeEnd = attrs.attrs + attrs.numAttrs;
                }
                return;
            }

            for (const Bindings * layer = &attrs; layer; layer = layer->baseLayer)
                if (layer->numAttrs != 0 && (withBottom || layer->baseLayer))
                    cursors[numCursors++] = {layer->attrs, layer->attrs + layer->numAttrs};

            pickSmallest();
        }

    public:
        iterator() noexcept {}

        reference operator*() const noexcept
        {
            return *current;
        }

        pointer operator->() const noexcept
        {
            return current;
        }

        iterator & operator++() noexcept
        {
            if (numCursors == 0) [[likely]] {
                if (++current == rangeEnd)
                    current = nullptr;
                return *this;
            }

            Symbol last = current->name;
            uint32_t kept = 0;
            for (uint32_t i = 0; i < numCursors; ++i) {
                Cursor c = cursors[i];
                while (c.current != c.end && c.current->name <= last)
                    ++c.current;
                if (c.current != c.end)
                    cursors[kept++] = c;
            }
            numCursors = kept;
            pickSmallest();
            return *this;
        }

        iterator operator++(int) noexcept
        {
            iterator tmp = *this;
            ++*this;
            return tmp;
        }

        bool operator==(const iterator & rhs) const noexcept
        {
            return current == rhs.current;
        }
    };

    using const_iterator = iterator;

    [[gnu::always_inline]]
    void push_back(const Attr & attr)
    {
        attrs[numAttrs++] = attr;
        numAttrsInChain = numAttrs;
    }

private:
    [[gnu::always_inline]]
    const Attr * getInLayer(Symbol name) const noexcept
    {
        auto first = attrs;
        auto last = first + numAttrs;
        const Attr * i = std::lower_bound(first, last, Attr{name, nullptr});
        if (i != last && i->name == name)
            return i;
        return nullptr;
    }

    const Attr * getLayered(Symbol name) const noexcept
    {
        for (auto layer = this; layer; layer = layer->baseLayer)
            if (auto attr = layer->getInLayer(name))
                return attr;
        return nullptr;
    }

public:
    /**
     * Get attribute by name or nullptr if no such attribute exists.
     */
    [[gnu::always_inline]]
    const Attr * get(Symbol name) const noexcept
    {
        if (!baseLayer) [[likely]]
            return getInLayer(name);
        return getLayered(name);
    }

    /**
     * Check if the layer chain is full.
     */
    bool isLayerListFull() const noexcept
    {
        return numLayers == Bindings::maxLayers;
    }

    /**
     * Test if the length of the linked list of layers is greater than 1.
     */
    bool isLayered() const noexcept
    {
        return numLayers > 1;
    }

    const_iterator begin() const
    {
        return const_iterator(*this);
    }

    const_iterator end() const
    {
        return const_iterator();
    }

    /**
     * The layer at the bottom of the chain, which is the whole set when
     * there is one layer
     */
    std::span<const Attr> bottomLayer() const noexcept
    {
        auto layer = this;
        while (layer->baseLayer)
            layer = layer->baseLayer;
        return {layer->attrs, layer->numAttrs};
    }

    /**
     * Number of attributes in the layers above the bottom one, counting
     * names that more than one of them has once per layer
     */
    size_type upperLayersSize() const noexcept
    {
        size_type n = 0;
        for (auto layer = this; layer->baseLayer; layer = layer->baseLayer)
            n += layer->numAttrs;
        return n;
    }

    /**
     * Walks the layers above the bottom one as the set shows them
     */
    const_iterator beginUpperLayers() const
    {
        return const_iterator(*this, false);
    }

    /**
     * The attributes of a set with one layer, in order
     */
    std::span<const Attr> flatAttrs() const noexcept
    {
        assert(!baseLayer);
        return {attrs, numAttrs};
    }

    Attr & operator[](size_type pos)
    {
        if (isLayered()) [[unlikely]]
            unreachable();
        return attrs[pos];
    }

    const Attr & operator[](size_type pos) const
    {
        if (isLayered()) [[unlikely]]
            unreachable();
        return attrs[pos];
    }

    void sort();

    /**
     * Returns the attributes in lexicographically sorted order.
     */
    std::vector<const Attr *> lexicographicOrder(const SymbolTable & symbols) const
    {
        /* Names compare as their first eight bytes, zero-padded, before
           they compare in full */
        struct Key
        {
            uint64_t prefix;
            std::string_view name;
            const Attr * attr;
        };

        std::vector<Key> keys;
        keys.reserve(size());
        for (auto & a : *this) {
            std::string_view name = symbols[a.name];
            uint64_t prefix = 0;
            memcpy(&prefix, name.data(), std::min<size_t>(sizeof prefix, name.size()));
            if constexpr (std::endian::native == std::endian::little)
                prefix = std::byteswap(prefix);
            keys.push_back({prefix, name, &a});
        }
        std::ranges::sort(keys, [](const Key & a, const Key & b) {
            if (a.prefix != b.prefix)
                return a.prefix < b.prefix;
            return a.name < b.name;
        });

        std::vector<const Attr *> res;
        res.reserve(keys.size());
        for (auto & k : keys)
            res.push_back(k.attr);
        return res;
    }

    friend class EvalMemory;
};

static_assert(std::forward_iterator<Bindings::iterator>);
static_assert(std::ranges::forward_range<Bindings>);

/**
 * A wrapper around Bindings that ensures that its always in sorted
 * order at the end. The only way to consume a BindingsBuilder is to
 * call finish(), which sorts the bindings.
 */
class BindingsBuilder final
{
public:
    // needed by std::back_inserter
    using value_type = Attr;
    using size_type = Bindings::size_type;

private:
    Bindings * bindings;
    Bindings::size_type capacity_;

    friend class EvalMemory;

    BindingsBuilder(EvalMemory & mem, SymbolTable & symbols, Bindings * bindings, size_type capacity)
        : bindings(bindings)
        , capacity_(capacity)
        , mem(mem)
        , symbols(symbols)
    {
    }

    bool hasBaseLayer() const noexcept
    {
        return bindings->baseLayer;
    }

    /**
     * If the bindings gets "layered" on top of another we need to recalculate
     * the number of unique attributes in the chain.
     *
     * This is done by either iterating over the base "layer" and the newly added
     * attributes and counting duplicates. If the base "layer" is big this approach
     * is inefficient and we fall back to doing per-element binary search in the base
     * "layer".
     */
    void finishSizeIfNecessary()
    {
        if (!hasBaseLayer())
            return;

        auto & base = *bindings->baseLayer;
        auto attrs = std::span(bindings->attrs, bindings->numAttrs);

        Bindings::size_type duplicates = 0;

        /* If the base bindings is smaller than the newly added attributes
           iterate using std::set_intersection to run in O(|base| + |attrs|) =
           O(|attrs|). Otherwise use an O(|attrs| * log(|base|)) per-attr binary
           search to check for duplicates. Note that if we are in this code path then
           |attrs| <= bindingsUpdateLayerRhsSizeThreshold, which 16 by default. We are
           optimizing for the case when a small attribute set gets "layered" on top of
           a much larger one. When attrsets are already small it's fine to do a linear
           scan, but we should avoid expensive iterations over large "base" attrsets. */
        if (attrs.size() > base.size()) {
            std::set_intersection(
                base.begin(),
                base.end(),
                attrs.begin(),
                attrs.end(),
                boost::make_function_output_iterator([&]([[maybe_unused]] auto && _) { ++duplicates; }));
        } else {
            for (const auto & attr : attrs) {
                if (base.get(attr.name))
                    ++duplicates;
            }
        }

        bindings->numAttrsInChain = base.numAttrsInChain + attrs.size() - duplicates;
    }

public:
    std::reference_wrapper<EvalMemory> mem;
    std::reference_wrapper<SymbolTable> symbols;

    [[gnu::always_inline]]
    void insert(Symbol name, Value * value, PosIdx pos = noPos)
    {
        insert(Attr(name, value, pos));
    }

    [[gnu::always_inline]]
    void insert(const Attr & attr)
    {
        push_back(attr);
    }

    [[gnu::always_inline]]
    void push_back(const Attr & attr)
    {
        assert(bindings->numAttrs < capacity_);
        bindings->push_back(attr);
    }

    void append(std::span<const Attr> attrs)
    {
        if (attrs.empty())
            return;
        assert(bindings->numAttrs + attrs.size() <= capacity_);
        std::ranges::copy(attrs, bindings->attrs + bindings->numAttrs);
        bindings->numAttrs += attrs.size();
        bindings->numAttrsInChain = bindings->numAttrs;
    }

    /**
     * Adds the attributes of `b1 // b2` in order. Needs room for both sets
     */
    void insertUpdate(const Bindings & b1, const Bindings & b2);

    /**
     * "Layer" the newly constructured Bindings on top of another attribute set.
     *
     * This effectively performs an attribute set merge, while giving preference
     * to attributes from the newly constructed Bindings in case of duplicate attribute
     * names.
     *
     * This operation amortizes the need to copy over all attributes and allows
     * for efficient implementation of attribute set merges (ExprOpUpdate::eval).
     */
    void layerOnTopOf(const Bindings & base) noexcept
    {
        bindings->baseLayer = &base;
        bindings->numLayers = base.numLayers + 1;
    }

    Value & alloc(Symbol name, PosIdx pos = noPos);

    Value & alloc(std::string_view name, PosIdx pos = noPos);

    const Bindings * finish()
    {
        bindings->sort();
        finishSizeIfNecessary();
        return bindings;
    }

    const Bindings * alreadySorted()
    {
        finishSizeIfNecessary();
        return bindings;
    }

    size_t capacity() const noexcept
    {
        return capacity_;
    }

    void grow(BindingsBuilder newBindings)
    {
        for (auto & i : *bindings)
            newBindings.push_back(i);
        std::swap(*this, newBindings);
    }

    friend struct ExprAttrs;
};

} // namespace nix
