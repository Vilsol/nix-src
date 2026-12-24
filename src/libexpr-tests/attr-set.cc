#include "nix/expr/tests/libexpr.hh"

#include <map>
#include <random>

namespace nix {

class AttrSetTest : public LibExprTest
{
protected:
    using Model = std::map<Symbol, Value *>;

    std::mt19937 random{42};
    std::vector<Symbol> names;

    AttrSetTest()
    {
        for (size_t i = 0; i < 400; ++i)
            names.push_back(createSymbol(("name" + std::to_string(i)).c_str()));
    }

    size_t upTo(size_t max)
    {
        return std::uniform_int_distribution<size_t>(0, max)(random);
    }

    std::pair<const Bindings *, Model> makeSet(size_t size, size_t nrNames)
    {
        Model model;
        while (model.size() < size)
            model[names[upTo(nrNames - 1)]] = state.allocValue(NixInt(upTo(1000)));
        auto attrs = state.buildBindings(size);
        for (auto & [name, value] : model)
            attrs.insert(name, value);
        return {attrs.finish(), model};
    }

    void check(const Bindings & attrs, const Model & model)
    {
        ASSERT_EQ(attrs.size(), model.size());
        auto i = model.begin();
        for (auto & attr : attrs) {
            ASSERT_NE(i, model.end());
            ASSERT_EQ(attr.name, i->first);
            ASSERT_EQ(attr.value, i->second);
            ++i;
        }
        ASSERT_EQ(i, model.end());
        for (auto & name : names) {
            auto attr = attrs.get(name);
            auto j = model.find(name);
            ASSERT_EQ(attr != nullptr, j != model.end());
            if (attr)
                ASSERT_EQ(attr->value, j->second);
        }
    }
};

TEST_F(AttrSetTest, updateBindings)
{
    for (size_t threshold : {0, 1, 16, 1000}) {
        std::vector<std::pair<const Bindings *, Model>> sets;
        for (size_t n = 0; n < 1000; ++n) {
            auto nrNames = 10 + upTo(390);
            if (sets.empty() || upTo(10) == 0) {
                sets.push_back(makeSet(1 + upTo(nrNames / 2), nrNames));
                continue;
            }
            auto lower = sets[sets.size() - 1 - upTo(std::min<size_t>(sets.size() - 1, 2))];
            auto upper =
                upTo(5) == 0 ? sets[upTo(sets.size() - 1)] : makeSet(1 + upTo(upTo(1) ? 3 : nrNames / 4), nrNames);
            auto model = upper.second;
            model.insert(lower.second.begin(), lower.second.end());
            auto result = state.mem.updateBindings(*lower.first, *upper.first, threshold);
            if (threshold == 0)
                ASSERT_FALSE(result->isLayered());
            ASSERT_NO_FATAL_FAILURE(check(*result, model));
            sets.emplace_back(result, std::move(model));
        }
        for (auto & [attrs, model] : sets)
            ASSERT_NO_FATAL_FAILURE(check(*attrs, model));
    }
}

} // namespace nix
