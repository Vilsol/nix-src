#include "nix/expr/attr-set.hh"
#include "nix/expr/eval-inline.hh"

#include <boost/container/small_vector.hpp>

#include <algorithm>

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

NIX_COUNTER(nrOpUpdateValuesCopied);

const Bindings * EvalMemory::updateBindings(const Bindings & lower, const Bindings & upper, size_t layerThreshold)
{
    /* Unless they are small, each layer has at least this many times as many attributes as the one on top of it. */
    constexpr size_t ratio = 2;
    /* Layers are merged anyway if the result isn't larger than this, since each layer has to be searched. */
    constexpr size_t mergeThreshold = 3;

    /* Allocate a layer with exactly the right size. `attrs` comes from `lower` and `upper`, which have to stay on the
       stack until its values are copied, since the garbage collector doesn't scan the buffer it is in. */
    auto makeLayer = [&](std::span<const Attr> attrs, const Bindings * base, size_t size) {
        auto result = allocBindings(attrs.size());
        std::copy(attrs.begin(), attrs.end(), result->attrs);
        asm volatile("" : : "X"(&lower), "X"(&upper));
        result->numAttrs = attrs.size();
        result->numAttrsInChain = size;
        result->baseLayer = base;
        result->numLayers = base ? base->numLayers + 1 : 1;
        nrOpUpdateValuesCopied += attrs.size();
        return result;
    };

    boost::container::small_vector<Attr, 64> merged;

    if (layerThreshold && upper.size() > layerThreshold && lower.size() * ratio <= upper.size()
        && !upper.isLayerListFull()) {
        /* Instead of copying `upper`, put the few attributes of `lower` that it doesn't override on top of it. */
        merged.reserve(lower.size());
        for (auto & attr : lower)
            if (!upper.get(attr.name))
                merged.push_back(attr);
        return merged.empty() ? &upper : makeLayer(merged, &upper, upper.size() + merged.size());
    }

    /* Decide how many of the topmost layers of `lower` are merged with `upper` into a new layer. The others are
       shared with `lower`. */
    size_t capacity = upper.size();
    uint32_t nrMerged = 0;
    const Bindings * base = &lower;
    while (base
           && (!layerThreshold || (capacity > layerThreshold && capacity * ratio > base->numAttrs)
               || capacity + base->numAttrs <= mergeThreshold || (!nrMerged && lower.isLayerListFull()))) {
        capacity += base->numAttrs;
        base = base->baseLayer;
        ++nrMerged;
    }

    merged.reserve(capacity);

    auto i = nrMerged ? Bindings::iterator(lower, nrMerged) : lower.end();
    auto iEnd = lower.end();
    size_t nrLower = 0;
    size_t nrNew = 0;

    for (auto & attr : upper) {
        while (i != iEnd && i->name < attr.name) {
            merged.push_back(*i);
            ++i;
            ++nrLower;
        }
        if (i != iEnd && i->name == attr.name)
            ++i;
        else if (!base || !base->get(attr.name))
            ++nrNew;
        merged.push_back(attr);
    }
    for (; i != iEnd; ++i) {
        merged.push_back(*i);
        ++nrLower;
    }

    /* If every attribute of `lower` is overridden, the result is `upper`. Small sets are copied: a literal has a
       position that must not show up in error messages about the result, and printing shows shared sets as
       `«repeated»`. */
    if (!base && !nrLower && upper.size() > layerThreshold)
        return &upper;

    return makeLayer(merged, base, lower.size() + nrNew);
}

void Bindings::iterator::selectLayer() noexcept
{
    auto cursors = layers.data();
    uint32_t nrLayers = layers.size();

    uint32_t name = noName;
    for (uint32_t i = 0; i < nrLayers; ++i)
        if (auto name2 = cursors[i].name(); name2 < name) {
            name = name2;
            active = i;
        }

    if (name == noName) {
        current = nullptr;
        return;
    }

    limit = noName;
    for (uint32_t i = 0; i < nrLayers; ++i) {
        if (i == active)
            continue;
        auto & cursor = cursors[i];
        if (cursor.name() == name)
            ++cursor.current;
        limit = std::min(limit, cursor.name());
    }

    current = cursors[active].current;
    end = cursors[active].end;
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

void Bindings::sort()
{
    std::sort(attrs, attrs + numAttrs);
}

Value::Value(BindingsBuilder & bindings)
    : Value(bindings.finish())
{
}

void Value::mkAttrs(BindingsBuilder & bindings)
{
    mkAttrs(bindings.finish());
}

} // namespace nix
