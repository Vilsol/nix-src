#include "nix/expr/parse-cache.hh"
#include "nix/expr/tests/libexpr.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/file-system.hh"
#include "nix/util/memory-source-accessor.hh"
#include "nix/util/mounted-source-accessor.hh"
#include "nix/util/tests/gmock-matchers.hh"

#include <fcntl.h>
#include <sys/stat.h>

namespace nix {

class ParseCacheTest : public LibExprTest
{
protected:
    std::filesystem::path tmpDir = createTempDir();
    AutoDelete delTmpDir{tmpDir, true};
    std::filesystem::path dir = tmpDir / "parse-cache-v1";

    ParseCacheTest()
    {
        setEnv("NIX_CACHE_HOME", tmpDir.c_str());
    }

    /**
     * An evaluator of its own, as if by another process.
     */
    struct Evaluator
    {
        bool readOnlyMode = true;
        fetchers::Settings fetchSettings{};
        EvalSettings evalSettings{readOnlyMode};
        EvalState state;

        Evaluator(ref<Store> store, uint64_t size)
            : state(
                  {},
                  store,
                  fetchSettings,
                  [&]() -> EvalSettings & {
                      evalSettings.nixPath = {};
                      evalSettings.parseCacheSize = size;
                      return evalSettings;
                  }(),
                  nullptr)
        {
        }
    };

    std::unique_ptr<Evaluator> makeEvaluator(uint64_t size = 1 << 20)
    {
        return std::make_unique<Evaluator>(openStore("dummy://"), size);
    }

    static SourcePath makeFile(std::string contents, std::string_view path = "dir/file.nix")
    {
        auto accessor = make_ref<MemorySourceAccessor>();
        accessor->setPathDisplay("«test»");
        return accessor->addFile(CanonPath(path), std::move(contents));
    }

    static std::string show(EvalState & state, const SourcePath & path)
    {
        std::ostringstream out;
        state.parseExprFromFile(path)->show(state.symbols, out);
        return out.str();
    }

    /**
     * The value or the error with its trace.
     */
    static std::string eval(EvalState & state, const SourcePath & path)
    {
        try {
            Value v;
            state.evalFile(path, v);
            state.forceValueDeep(v);
            std::ostringstream out;
            v.print(state, out);
            return out.str();
        } catch (Error & e) {
            std::ostringstream out;
            showErrorInfo(out, e.info(), true);
            return out.str();
        }
    }

    std::vector<std::filesystem::path> files()
    {
        std::vector<std::filesystem::path> files;
        if (pathExists(dir))
            for (auto & i : std::filesystem::directory_iterator(dir))
                files.push_back(i.path());
        return files;
    }
};

/* All kinds of expressions, some of them big enough to be decoded on demand. */
static const std::vector<std::string> expressions = {
    "1",
    "-9223372036854775807",
    "1.5e300",
    "\"\"",
    "\"a\\nb\\\"\\${c}\"",
    "''\n  two\n    lines ${toString 1}\n''",
    "null",
    "true && false || !true -> 1 == 2 && 3 != 4",
    "1 + 2 - 3 * 4 / 5",
    "[ ]",
    "[ 1 \"a\" [ ] { } (x: x) ]",
    "[ 1 2 ] ++ [ 3 ]",
    "1 < 2 && 2 <= 3 && 4 > 3 && 5 >= 4",
    "{ a.b.c = 1; a.b.d = 2; a.\"x y\" = 3; }.a",
    "{ a = 1; } // { b = 2; } // { a = 3; }",
    "{ ${\"a\" + \"b\"} = 1; ${null} = 2; c = 3; }",
    "rec { z = y + 1; y = x + 1; x = 1; ${\"d\" + \"e\"} = z; }",
    "let z = y + 1; y = x + 1; x = 1; in [ x y z ]",
    "let { body = a; a = 1; }",
    "let a = { x = 1; y = 2; }; b = 3; in { inherit a b; inherit (a) x y; }",
    "let a = { x = 1; }; inherit (a) x; in rec { inherit (b) c; b = { c = x; }; inherit x; }",
    "with { a = 1; b = 2; }; with { b = 3; }; [ a b ]",
    "with { a = 1; }; let f = x: with { c = x; }; a + c; in f 2",
    "with { true = 1; x = 5; }; [ true x ]",
    "(a: b: c: [ c b a ]) 1 2 3",
    "({ b, a ? b + 1, z ? a }: [ a b z ]) { b = 1; }",
    "(args@{ b, a ? args.b, ... }: [ a b args.c ]) { b = 1; c = 2; }",
    "({ b, ... }@args: args // { d = b; }) { b = 1; c = 2; }",
    "{ a.b = 1; } ? a.b",
    "{ a.b = 1; } ? a.\"${\"c\"}\"",
    "{ a.b = 1; }.a.c or { d = 1; }",
    "{ a.b = 1; }.a.${\"b\"}",
    "if 1 == 1 then { a = 1; } else { b = 2; }",
    "assert 1 == 1; 2",
    "[ ./. ./a ../b/c.nix ./${\"d\"}/e a/b ]",
    "__curPos",
    "{ a = __curPos; f = x: { y = __curPos; }; }.f 1",
    "builtins.unsafeGetAttrPos \"b\" { a = 1;\n  b = 2; }",
    "let x = { inherit (y) a; }; y.a = 1; in builtins.unsafeGetAttrPos \"a\" x",
    "builtins.functionArgs ({ a, b ? 1, c ? throw \"not needed\" }: 1)",
    "let xs = map (n: if n == 0 then \"zero, a string that is long enough\" else { value = n; }) [ 0 1 2 ]; in xs ++ xs",
    /* Errors */
    "throw \"message\"",
    "{ a = 1; }.b",
    "let f = { a, b }: a; in f { a = 1; }",
    "let f = { a }: a; in f { a = 1; c = 2; }",
    "{ a = { b = [ (throw \"deep inside of a value that is long enough to be decoded on demand\") ]; }; }",
    "let x = { long = \"long enough to be decoded on demand\"; y = abort \"no\"; }; in x.y",
    "assert { a = 1; b = [ 1 2 ]; } == { a = 1; b = [ 1 3 ]; }; 1",
    "let f = x: if x == 0 then 1 + \"a\" else f (x - 1); in f 3",
    "1 + { }",
    "let x = x; in x",
};

TEST_F(ParseCacheTest, sameExpressions)
{
    std::vector<SourcePath> paths;
    for (auto & s : expressions)
        paths.push_back(makeFile(s));

    std::vector<std::string> shown, results;
    {
        auto e = makeEvaluator(0);
        for (auto & path : paths) {
            shown.push_back(show(e->state, path));
            results.push_back(eval(e->state, path));
        }
    }
    ASSERT_TRUE(files().empty());

    for (int i = 0; i < 2; i++) {
        auto e = makeEvaluator();
        /* Symbols that exist already change the order of attributes and variables. */
        for (auto name : {"z", "y", "x", "c", "b", "a"})
            e->state.symbols.create(name);
        for (size_t n = 0; n < paths.size(); n++) {
            if (i) {
                EXPECT_EQ(eval(e->state, paths[n]), results[n]) << expressions[n];
            }
            EXPECT_EQ(show(e->state, paths[n]), shown[n]) << expressions[n];
        }
    }
    ASSERT_EQ(files().size(), 1);
}

TEST_F(ParseCacheTest, usedForSameContentsElsewhere)
{
    auto e = makeEvaluator();
    std::string contents = "{ a = ./b; pos = __curPos.file; }";
    EXPECT_EQ(eval(e->state, makeFile(contents, "x/f.nix")), "{ a = «test»/x/b; pos = \"/x/f.nix\"; }");
    e.reset();
    ASSERT_EQ(files().size(), 1);
    e = makeEvaluator();
    EXPECT_EQ(eval(e->state, makeFile(contents, "y/z/f.nix")), "{ a = «test»/y/z/b; pos = \"/y/z/f.nix\"; }");
    e.reset();
    ASSERT_EQ(files().size(), 1);
}

TEST_F(ParseCacheTest, lockedInputsAreNotRead)
{
    StorePath storePath("g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-source");
    CanonPath mountPoint(store->printStorePath(storePath));

    auto run = [&](std::string contents, std::string fingerprint) {
        auto e = makeEvaluator();
        auto accessor = make_ref<MemorySourceAccessor>();
        accessor->addFile(CanonPath("file.nix"), std::move(contents));
        accessor->fingerprint = fingerprint;
        e->state.storeFS->mount(mountPoint, accessor);
        e->state.allowPath(storePath);
        return show(e->state, e->state.rootPath(mountPoint / "file.nix"));
    };

    EXPECT_EQ(run("1", "a"), "1");
    /* This can't happen in reality. */
    EXPECT_EQ(run("2", "a"), "1");
    EXPECT_EQ(run("2", "b"), "2");
    EXPECT_EQ(run("2", ""), "2");
    /* Not even if it isn't cached. */
    auto before = files();
    EXPECT_EQ(run("/etc", "c"), "/etc");
    EXPECT_NE(files(), before);
    before = files();
    EXPECT_EQ(run("/etc", "c"), "/etc");
    EXPECT_EQ(files(), before);
}

TEST_F(ParseCacheTest, sameOrderOfSymbols)
{
    /* `forceValueDeep()` visits attributes in the order in which their names were created. */
    auto path = makeFile("{ zz2 = throw \"first\"; zz1 = throw \"second\"; }");
    for (int i = 0; i < 2; i++) {
        auto e = makeEvaluator();
        EXPECT_THAT(eval(e->state, path), ::testing::HasSubstr("first"));
    }
}

TEST_F(ParseCacheTest, docComments)
{
    auto path =
        makeFile("{\n  /** Documentation of f. */\n  f = x: { a = \"long enough to be decoded on demand\"; };\n}");
    for (int i = 0; i < 2; i++) {
        auto e = makeEvaluator();
        Value v;
        e->state.evalFile(path, v);
        auto f = v.attrs()->get(e->state.symbols.create("f"));
        ASSERT_TRUE(f);
        e->state.forceValue(*f->value, noPos);
        EXPECT_EQ(e->state.getDocCommentForPos(f->pos).getInnerText(e->state.positions), "Documentation of f. \n");
        auto doc = e->state.getDoc(*f->value);
        ASSERT_TRUE(doc);
        EXPECT_THAT(doc->doc, ::testing::HasSubstr("Documentation of f."));
    }
}

TEST_F(ParseCacheTest, notCached)
{
    /* What every evaluator parses. */
    show(makeEvaluator()->state, makeFile("1"));
    auto before = files();

    /* Absolute paths, and a warning. */
    for (auto s : {"/etc", "[ /a/b ]", "let or = 1; in [ (x: x) or ]"}) {
        auto e = makeEvaluator();
        show(e->state, makeFile(s));
        e.reset();
        EXPECT_EQ(files(), before) << s;
    }
}

TEST_F(ParseCacheTest, damagedFiles)
{
    std::pmr::monotonic_buffer_resource memory;
    std::pmr::polymorphic_allocator<char> alloc{&memory};
    ExprString expr(alloc, "some string");
    ParserRecord record;
    record.origin.emplace(state.positions.addOrigin(Pos::Origin(), 100));

    auto cache = ParseCache::create("context", 1 << 20);
    auto contents = cache->keyOfContents("contents");
    auto file = cache->keyOfFile("fingerprint", CanonPath("a"));
    cache->add(contents, expr, std::move(record), state.symbols);
    cache->addFile(file, contents);
    cache->flush();

    std::string expected(ParseCache::create("context", 1 << 20)->find(file, memory).value());
    EXPECT_FALSE(ParseCache::create("other", 1 << 20)->find(file, memory));
    ASSERT_EQ(files().size(), 1);
    auto path = files()[0];
    auto good = readFile(path);

    size_t nrFound = 0;
    auto check = [&](std::string_view damaged) {
        writeFile(path, damaged, 0600);
        auto cache = ParseCache::create("context", 1 << 20);
        for (auto & key : {contents, file})
            if (auto data = cache->find(key, memory)) {
                nrFound++;
                EXPECT_EQ(*data, expected);
            }
    };

    for (size_t i = 0; i < good.size(); i++)
        for (int bit = 0; bit < 8; bit++) {
            auto damaged = good;
            damaged[i] ^= 1 << bit;
            check(damaged);
        }
    /* The file key and the unused field don't matter if we look for the contents, and vice versa. */
    EXPECT_GT(nrFound, 0);
    EXPECT_LT(nrFound, good.size() * 8);

    nrFound = 0;
    for (size_t i = 0; i < good.size(); i++)
        check(std::string_view(good).substr(0, i));
    check(std::string(100000, 0));
    check(std::string(100000, '\xff'));
    EXPECT_EQ(nrFound, 0);
}

TEST_F(ParseCacheTest, replacesDamagedFiles)
{
    auto path = makeFile("rec { a = b + 1; b = 2; c = { d = \"long enough to be decoded on demand\"; }; }");
    auto e = makeEvaluator();
    auto expected = eval(e->state, path);
    e.reset();
    ASSERT_EQ(files().size(), 1);
    auto file = files()[0];
    auto good = readFile(file);

    /* Everything, or everything except the lists at the beginning. */
    for (size_t n : {good.size(), good.size() - 200}) {
        writeFile(file, good.substr(0, good.size() - n) + std::string(n, 'x'), 0600);
        for (int i = 0; i < 2; i++) {
            auto before = files();
            auto e = makeEvaluator();
            EXPECT_EQ(eval(e->state, path), expected);
            e.reset();
            if (i)
                EXPECT_EQ(files(), before);
            else
                EXPECT_NE(files(), before);
        }
        for (auto & i : files())
            deletePath(i);
    }
}

TEST_F(ParseCacheTest, foreignFiles)
{
    auto path = makeFile("1 + 1");
    auto e = makeEvaluator();
    show(e->state, path);
    e.reset();
    ASSERT_EQ(files().size(), 1);
    auto file = files()[0];

    /* Others may write to it. */
    ASSERT_EQ(::chmod(file.c_str(), 0666), 0);
    e = makeEvaluator();
    show(e->state, path);
    e.reset();
    EXPECT_EQ(files().size(), 2);

    /* Things that aren't files. */
    for (auto & i : files())
        deletePath(i);
    createDir(file);
    ASSERT_EQ(::mkfifo((file.string() + "x").c_str(), 0600), 0);
    createSymlink("/dev/zero", file.string() + "y");
    e = makeEvaluator();
    EXPECT_EQ(show(e->state, path), "(1 + 1)");
}

TEST_F(ParseCacheTest, readOnlyFolder)
{
    auto path = makeFile("1 + 1");
    writeFile(dir, "not a folder");
    auto e = makeEvaluator();
    EXPECT_EQ(show(e->state, path), "(1 + 1)");
    e.reset();
    EXPECT_EQ(readFile(dir), "not a folder");
}

TEST_F(ParseCacheTest, staysSmall)
{
    uint64_t maxSize = 100000;
    for (int i = 0; i < 60; i++) {
        auto e = makeEvaluator(maxSize);
        for (int j = 0; j < 3; j++)
            show(e->state, makeFile(fmt("\"%d %d %s\"", i, j, std::string(1000, 'x'))));
        /* This one is always needed. */
        show(e->state, makeFile("1 + 1"));
        e.reset();
        uint64_t size = 0;
        for (auto & file : files())
            size += std::filesystem::file_size(file);
        ASSERT_LE(size, maxSize);
        ASSERT_LE(files().size(), 12);
    }
}

TEST_F(ParseCacheTest, severalWriters)
{
    std::vector<SourcePath> paths;
    for (int i = 0; i < 20; i++)
        paths.push_back(makeFile(fmt("{ a = %d; }", i)));
    std::vector<std::unique_ptr<Evaluator>> evaluators;
    for (int i = 0; i < 4; i++) {
        evaluators.push_back(makeEvaluator());
        for (int j = i; j < 20; j += 2)
            show(evaluators.back()->state, paths[j]);
    }
    evaluators.clear();
    auto n = files().size();
    auto e = makeEvaluator();
    for (int i = 0; i < 20; i++)
        EXPECT_EQ(show(e->state, paths[i]), fmt("{ a = %d; }", i));
    e.reset();
    EXPECT_EQ(files().size(), n);
}

} // namespace nix
