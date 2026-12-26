#include <boost/unordered/concurrent_flat_map.hpp>
#include <fstream>
#include <gtest/gtest.h>

#include "nix/store/derivation/aterm.hh"
#include "nix/store/derivation/masked.hh"
#include "nix/store/gc-store.hh"
#include "nix/store/local-store.hh"
#include "nix/store/globals.hh"
#include "nix/store/sqlite.hh"
#include "nix/store/store-open.hh"
#include "nix/util/configuration.hh"
#include "nix/util/experimental-features.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/serialise.hh"

#include "nix/util/archive.hh"
#include "nix/util/memory-source-accessor.hh"

namespace nix {

TEST(LocalStore, storeDir_absolutePath)
{
    std::filesystem::path storeDir =
#ifdef _WIN32
        "C:\\";
#else
        "/";
#endif
    storeDir /= "nix";
    storeDir /= "store";
    LocalStoreConfig config{"", {{"store", storeDir.string()}}};
    EXPECT_EQ(config.storeDir, storeDir.string());
}

TEST(LocalStore, storeDir_relativePath_rejected)
{
    EXPECT_THROW(LocalStoreConfig("", {{"store", (std::filesystem::path{"nix"} / "store").string()}}), UsageError);
}

TEST(LocalStore, storeDir_empty_rejected)
{
    EXPECT_THROW(LocalStoreConfig("", {{"store", ""}}), UsageError);
}

TEST(LocalStore, constructConfig_rootQueryParam)
{
#ifdef _WIN32
    constexpr std::string_view root = "C:\\foo\\bar";
#else
    constexpr std::string_view root = "/foo/bar";
#endif
    LocalStoreConfig config{
        "",
        {
            {
                "root",
                std::string{root},
            },
        },
    };

    EXPECT_EQ(config.rootDir.get(), std::optional<AbsolutePath>{std::string{root}});
}

TEST(LocalStore, constructConfig_rootPath)
{
#ifdef _WIN32
    constexpr std::string_view root = "C:\\foo\\bar";
#else
    constexpr std::string_view root = "/foo/bar";
#endif
    LocalStoreConfig config{std::string{root}, {}};

    EXPECT_EQ(config.rootDir.get(), std::optional<AbsolutePath>{std::string{root}});
}

TEST(LocalStore, constructConfig_to_string)
{
    LocalStoreConfig config{"", {}};
    EXPECT_EQ(config.getReference().to_string(), "local");
}

#ifndef _WIN32 /* Windows doesn't exactly have a notion of canonicalation for now. */

class LocalStoreCanonicalisationTest : public ::testing::TestWithParam<std::tuple<HashAlgorithm>>
{
protected:
    AutoDelete tempStoreDir;
    std::shared_ptr<LocalStoreConfig> config;
    std::shared_ptr<LocalStore> store; // Inexplicably, ref doesn't have a .release() method.

    void SetUp() override
    {
        tempStoreDir = canonPath(createTempDir(), /*resolveSymlinks=*/true);
        config = std::make_shared<LocalStoreConfig>(tempStoreDir.path(), StoreConfig::Params{});
        store = std::make_shared<LocalStore>(ref{config});
    }

    void TearDown() override
    {
        tempStoreDir.deletePath();
        store.reset();
    }

    void assertCanonicalPermissions(const std::filesystem::path & path)
    {
        auto st = lstat(path);

        /* TODO: Figure out how to test xattrs properly. Maybe with posix ACLs?
           But xattrs are unavailable in the nix sandbox, so that would have to
           also run in NixOS tests? */

        auto modeTypeMaskedOut = st.st_mode & ~S_IFMT;

        /* Store mtime is always 1 sec into the epoch. */
        ASSERT_EQ(st.st_mtime, 1);

        if (S_ISLNK(st.st_mode)) {
            /* Linux e.g. always has 0777 permissions on proper symlinks (although not
               magiclinks, but those cannot appear in the store). Other OS-es (macOS, BSDs)
               do actually store the mode bits of a symlink and allow them to be modified.
               On Darwin, it even affects the behavior of readlink by requiring read bit,
               but does not require it for traversal. We match Linux's 0777 there. Write
               bit is irrelevant, because the only way to modify symlink is to unlink and recreate
               it. */
            ASSERT_EQ(modeTypeMaskedOut, 0777);
        } else if (S_ISREG(st.st_mode)) {
            ASSERT_TRUE(modeTypeMaskedOut == 0555 || modeTypeMaskedOut == 0444);
        } else if (S_ISDIR(st.st_mode)) {
            ASSERT_EQ(modeTypeMaskedOut, 0555);
            for (const auto & p : DirectoryIterator{path})
                assertCanonicalPermissions(p.path());
        } else {
            FAIL() << fmt("unknown file type at %1%", PathFmt(path));
        }
    }

    HashAlgorithm getHashAlgo() const
    {
        return std::get<HashAlgorithm>(GetParam());
    }
};

TEST_P(LocalStoreCanonicalisationTest, flatFitsInMemory)
{
    using namespace std::string_view_literals;
    StringSource source{"very simple file"sv};
    auto sp = store->addToStoreFromDump(
        source,
        "flat",
        FileSerialisationMethod::Flat,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair,
        nullptr);
    assertCanonicalPermissions(store->toRealPath(sp));
    StringSink narDump;
    dumpString(source.s, narDump);
    StringSource narSource{narDump.s};
    auto sp2 = store->addToStoreFromDump(
        narSource,
        "nar",
        FileSerialisationMethod::NixArchive,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair,
        nullptr);
    assertCanonicalPermissions(store->toRealPath(sp2));
}

TEST_P(LocalStoreCanonicalisationTest, simpleNar)
{
    auto accessor = make_ref<MemorySourceAccessor>();
    MemorySink memorySink{*accessor};
    memorySink.createDirectory(CanonPath::root);
    memorySink.createRegularFile(CanonPath("/regular"), [](auto & crf) { crf("test"); });
    memorySink.createRegularFile(CanonPath("/executable"), [](auto & crf) {
        crf("test");
        crf.isExecutable();
    });
    memorySink.createDirectory(CanonPath("/dir"));
    memorySink.createRegularFile(CanonPath("/dir/regular"), [](auto & crf) { crf("test 2"); });
    memorySink.createRegularFile(CanonPath("/dir/executable"), [](auto & crf) {
        crf("test 2");
        crf.isExecutable();
    });
    memorySink.createSymlink(CanonPath("/symlink"), "some target");
    memorySink.createSymlink(CanonPath("/dir/symlink"), "..");
    auto source = sinkToSource([&accessor](Sink & sink) { accessor->dumpPath(CanonPath::root, sink); });
    auto sp = store->addToStoreFromDump(
        *source,
        "nar-from-dump",
        FileSerialisationMethod::NixArchive,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair,
        nullptr);
    assertCanonicalPermissions(store->toRealPath(sp));

    memorySink.createRegularFile(CanonPath("/other"), [](auto & crf) { crf(""); });
    auto sp2 = store->addToStoreSlow("nar-slow", {accessor}, ContentAddressMethod::Raw::NixArchive, getHashAlgo()).path;
    assertCanonicalPermissions(store->toRealPath(sp2));

    Finally restoreNarBufferSize{[oldSize = settings.getLocalSettings().narBufferSize.get()]() {
        settings.getLocalSettings().narBufferSize.assign(oldSize);
    }};
    // So that we always spill to the file system.
    settings.getLocalSettings().narBufferSize = 0;

    memorySink.createDirectory(CanonPath("/dir/entirely-something-else"));
    StringSink narDump;
    accessor->dumpPath(CanonPath::root, narDump);
    StringSource narSource{narDump.s};
    auto sp3 = store->addToStoreFromDump(
        narSource,
        "nar-from-dump-spilled",
        FileSerialisationMethod::NixArchive,
        /* For the purposes of this test, it doesn't really matter to vary the hashing method. */
        ContentAddressMethod::Raw::NixArchive,
        getHashAlgo(),
        {},
        NoRepair,
        nullptr);
    assertCanonicalPermissions(store->toRealPath(sp3));
}

INSTANTIATE_TEST_SUITE_P(
    LocalStoreCanonicalisation,
    LocalStoreCanonicalisationTest,
    ::testing::Combine(
        ::testing::Values(
            HashAlgorithm::SHA256,
            /* Other algorithms are included because SHA256 is special-cased in some places,
               to avoid computing narHash twice. */
            HashAlgorithm::SHA1,
            HashAlgorithm::SHA512,
            HashAlgorithm::MD5)),
    [](const ::testing::TestParamInfo<LocalStoreCanonicalisationTest::ParamType> & info) {
        return std::string(printHashAlgo(std::get<HashAlgorithm>(info.param)));
    });

/**
 * The garbage collector must not trust a path info cache entry that
 * says that a path is invalid, since another process may have
 * registered the path (and a root for it) in the meantime.
 */
TEST(LocalStore, collectGarbage_ignoresStalePathInfoCache)
{
    auto tmpRoot = createTempDir();
    AutoDelete delTmpRoot(tmpRoot, true);

    auto uri = fmt("local?root=%s", tmpRoot.string());

    std::string contents = "hello";
    std::string name = "stale-path-info-cache";

    /* The store that will do the garbage collection. */
    auto gcStore = openStore(uri).dynamic_pointer_cast<LocalStore>();
    ASSERT_TRUE(gcStore);

    auto path = gcStore->makeFixedOutputPath(
        name,
        FixedOutputInfo{
            .method = FileIngestionMethod::Flat,
            .hash = hashString(HashAlgorithm::SHA256, contents),
            .references = {},
        });

    /* Make `gcStore` cache the fact that `path` is invalid. */
    EXPECT_THROW(gcStore->queryPathInfo(path), InvalidPath);

    /* Add `path` and a root for it using another store instance,
       which has its own path info cache, like another process
       would. Close it afterwards so that `path` is not a temporary
       root. */
    {
        auto otherStore = openStore(uri).dynamic_pointer_cast<LocalStore>();
        ASSERT_TRUE(otherStore);
        StringSource source{contents};
        auto added = static_cast<Store &>(*otherStore)
                         .addToStoreFromDump(
                             source,
                             name,
                             FileSerialisationMethod::Flat,
                             ContentAddressMethod::Raw::Flat,
                             HashAlgorithm::SHA256);
        ASSERT_EQ(added, path);
        otherStore->addPermRoot(path, tmpRoot / "root");
    }

    /* Without this, the test wouldn't test anything. */
    ASSERT_FALSE(gcStore->isValidPath(path));

    GCOptions options;
    GCResults results;
    gcStore->collectGarbage(options, results);

    EXPECT_FALSE(results.paths.contains(gcStore->printStorePath(path)));
    EXPECT_TRUE(pathExists(gcStore->toRealPath(path)));
    EXPECT_TRUE(openStore(uri)->isValidPath(path));
}

/* Tests that the path info cache agrees with the database. */
class LocalStorePathInfoCacheTest : public ::testing::Test
{
protected:
    AutoDelete tempStoreDir;
    std::shared_ptr<LocalStore> store;

    void SetUp() override
    {
        tempStoreDir = canonPath(createTempDir(), /*resolveSymlinks=*/true);
        store = openStore();
    }

    void TearDown() override
    {
        store.reset();
        tempStoreDir.deletePath();
    }

    /* A fresh store object has an empty cache, so it sees what the
       database actually contains. */
    std::shared_ptr<LocalStore> openStore()
    {
        auto config = std::make_shared<LocalStoreConfig>(tempStoreDir.path(), StoreConfig::Params{});
        return std::make_shared<LocalStore>(ref{config});
    }

    ValidPathInfo makeInfo(const StorePath & path)
    {
        ValidPathInfo info{path, UnkeyedValidPathInfo(*store, Hash::dummy)};
        info.narSize = 1;
        return info;
    }

    const StorePath path{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-foo"};
};

TEST_F(LocalStorePathInfoCacheTest, rollbackLeavesNoCachedHit)
{
    auto info = makeInfo(path);
    info.references.insert(StorePath{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-missing"});
    EXPECT_THROW(store->registerValidPaths({{path, info}}), InvalidPath);
    EXPECT_FALSE(openStore()->isValidPath(path));
    EXPECT_FALSE(store->isValidPath(path));
}

TEST_F(LocalStorePathInfoCacheTest, registrationClearsCachedMiss)
{
    EXPECT_THROW(store->queryPathInfo(path), InvalidPath);
    /* Registered by "another process", then re-registered by us. */
    openStore()->registerValidPaths({{path, makeInfo(path)}});
    store->registerValidPaths({{path, makeInfo(path)}});
    EXPECT_TRUE(store->isValidPath(path));
}

TEST_F(LocalStorePathInfoCacheTest, cachedInfoMatchesDatabase)
{
    store->registerValidPaths({{path, makeInfo(path)}});
    EXPECT_EQ(store->queryPathInfo(path)->registrationTime, openStore()->queryPathInfo(path)->registrationTime);
}

TEST_F(LocalStorePathInfoCacheTest, closuresMatchDatabase)
{
    auto closure = [&](LocalStore & store, const StorePath & path) {
        StorePathSet res;
        store.computeFSClosure(path, res);
        return res;
    };
    auto add = [&](LocalStore & store, const StorePath & path, const StorePathSet & references) {
        auto info = makeInfo(path);
        info.references = references;
        store.registerValidPaths({{path, info}});
    };

    StorePath b{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-b"}, c{"cccccccccccccccccccccccccccccccc-c"},
        d{"dddddddddddddddddddddddddddddddd-d"};

    EXPECT_EQ(closure(*store, b), StorePathSet{});
    add(*store, path, {});
    add(*store, b, {path, b});
    EXPECT_EQ(closure(*store, b), (StorePathSet{path, b}));

    /* A new path, and another reference of a known one. */
    add(*store, c, {});
    EXPECT_EQ(closure(*store, b), (StorePathSet{path, b}));
    add(*store, path, {c});
    EXPECT_EQ(closure(*store, b), (StorePathSet{path, b, c}));

    /* The same by "another process". */
    auto other = openStore();
    add(*other, d, {b});
    add(*other, c, {d});
    EXPECT_EQ(closure(*store, b), (StorePathSet{path, b, c, d}));

    StorePath e{"iiiiiiiiiiiiiiiiiiiiiiiiiiiiiiii-e"};
    add(*store, e, {});
    EXPECT_EQ(closure(*store, e), StorePathSet{e});
    writeFile(store->toRealPath(e), "");
    GCResults results;
    other->collectGarbage({.action = GCOptions::gcDeleteDead}, results);
    ASSERT_FALSE(openStore()->isValidPath(e));
    EXPECT_EQ(closure(*store, e), StorePathSet{});

    /* Deleted by ourselves. */
    add(*store, e, {});
    EXPECT_EQ(closure(*store, e), StorePathSet{e});
    writeFile(store->toRealPath(e), "");
    store->collectGarbage({.action = GCOptions::gcDeleteDead}, results);
    EXPECT_EQ(closure(*store, e), StorePathSet{});
    /* Under another ID. */
    add(*store, e, {e});
    EXPECT_EQ(closure(*store, e), StorePathSet{e});
}

TEST_F(LocalStorePathInfoCacheTest, signatureUpdatesAreVisible)
{
    auto sig1 = Signature::parse(
        "key1:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==");
    auto sig2 = Signature::parse(
        "key2:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==");

    auto info = makeInfo(path);
    store->registerValidPaths({{path, info}});
    EXPECT_TRUE(store->queryPathInfo(path)->sigs.empty());

    info.sigs.insert(sig1);
    store->registerValidPaths({{path, info}});
    EXPECT_EQ(store->queryPathInfo(path)->sigs, std::set<Signature>{sig1});

    store->addSignatures(path, {sig2});
    EXPECT_EQ(store->queryPathInfo(path)->sigs, (std::set<Signature>{sig1, sig2}));
}

TEST_F(LocalStorePathInfoCacheTest, addSignaturesToInvalidPath)
{
    EXPECT_THROW(store->addSignatures(path, {}), InvalidPath);
    EXPECT_FALSE(store->isValidPath(path));
}

#endif

/* Tests that `addMultipleToStore()` only registers what it has verified, since the daemon calls it for any client. */
class LocalStoreAddMultipleTest : public LocalStorePathInfoCacheTest
{
protected:
    const std::string nar = [] {
        StringSink sink;
        dumpString("contents", sink);
        return std::move(sink.s);
    }();

    const Hash narHash = hashString(HashAlgorithm::SHA256, nar);
    const Hash falseHash = hashString(HashAlgorithm::SHA256, "something else");

    using Entry = std::pair<Hash, StorePathSet>;

    void add(const std::vector<Entry> & entries)
    {
        Store::PathsSource paths;
        for (auto & [hash, references] : entries) {
            ValidPathInfo info{path, UnkeyedValidPathInfo(*store, hash)};
            info.narSize = nar.size();
            info.references = references;
            paths.emplace_back(std::move(info), std::make_unique<StringSource>(nar));
        }
        Activity act(*logger, lvlDebug, actUnknown);
        store->addMultipleToStore(std::move(paths), act, NoRepair, NoCheckSigs);
    }
};

TEST_F(LocalStoreAddMultipleTest, repeatedPath)
{
    std::vector<Entry> entries(20, {narHash, {}});
    entries.emplace_back(falseHash, StorePathSet{});
    add(entries);
    EXPECT_EQ(store->queryPathInfo(path)->narHash, narHash);
}

TEST_F(LocalStoreAddMultipleTest, reusesOnlyWhatWasVerified)
{
    /* The path is unpacked, but can't be registered. */
    EXPECT_THROW(add({{narHash, {StorePath{"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-missing"}}}}), InvalidPath);
    ASSERT_TRUE(pathExists(store->toRealPath(path)));

    EXPECT_THROW(add({{falseHash, {}}}), HashMismatchError);
    EXPECT_FALSE(store->isValidPath(path));

    add({{narHash, {}}});
    EXPECT_EQ(store->queryPathInfo(path)->narHash, narHash);
}

/* Tests how the output paths of derivations are verified when they are registered. */
class LocalStoreDrvHashesTest : public LocalStorePathInfoCacheTest
{
protected:
    Derivation makeDrv(const std::string & name, const std::string & x, const std::vector<StorePath> & inputDrvs = {})
    {
        Derivation drv;
        drv.name = name;
        drv.platform = "x86_64-linux";
        drv.builder = "/bin/sh";
        drv.env = {{"x", x}, {"out", ""}};
        drv.outputs.insert_or_assign("out", DerivationOutput{DerivationOutput::Deferred{}});
        for (auto & path : inputDrvs)
            drv.inputs.insert(SingleDerivedPath::Built{makeConstantStorePathRef(path), "out"});
        fillInOutputPaths(drv, *store);
        return drv;
    }

    /* What another process would start with. */
    void forget()
    {
        derivation::masked::hashes.clear();
        store = openStore();
    }
};

TEST_F(LocalStoreDrvHashesTest, contentsNotDeterminedByPath)
{
    /* Like a derivation that is the output of another one, which may be built again with another result. */
    StorePath depPath{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-dep.drv"};
    auto addDep = [&](const Derivation & drv, RepairFlag repair) {
        StringSink nar;
        dumpString(derivation::unparse(drv, *store), nar);
        ValidPathInfo info{depPath, UnkeyedValidPathInfo(*store, hashString(HashAlgorithm::SHA256, nar.s))};
        info.narSize = nar.s.size();
        StringSource source(nar.s);
        store->addToStore(info, source, repair, NoCheckSigs);
    };

    auto dep1 = makeDrv("dep", "1"), dep2 = makeDrv("dep", "2");
    addDep(dep1, NoRepair);
    auto user1 = makeDrv("user", "1", {depPath}), user2 = makeDrv("user", "2", {depPath});
    forget();
    store->writeDerivation(user1);

    addDep(dep2, Repair);
    EXPECT_THROW(store->writeDerivation(user2), Error);

    /* Doesn't take exponential time. */
    std::vector<StorePath> inputs{depPath};
    for (int i = 0; i < 40; i++) {
        auto n = std::to_string(i);
        inputs = {
            store->writeDerivation(makeDrv("left", n, inputs)), store->writeDerivation(makeDrv("right", n, inputs))};
    }
    auto last = makeDrv("last", "1", inputs);
    forget();
    store->writeDerivation(last);
}

TEST_F(LocalStoreDrvHashesTest, hashesAreRemembered)
{
    auto a = store->writeDerivation(makeDrv("a", "1"));
    auto b = store->writeDerivation(makeDrv("b", "1", {a}));
    auto user1 = makeDrv("user", "1", {b}), user2 = makeDrv("user", "2", {b}), user3 = makeDrv("user", "3", {b});
    auto wrong = user1;
    wrong.outputs = user2.outputs;
    wrong.env = user2.env;
    wrong.env["x"] = "4";

    forget();
    store->writeDerivation(user1);

    /* Now the inputs are not read again. */
    auto aPath = store->toRealPath(a);
    auto contents = readFile(aPath);
    std::filesystem::remove(aPath);
    forget();
    store->writeDerivation(user2);
    std::ofstream(aPath) << contents;

    forget();
    EXPECT_THROW(store->writeDerivation(wrong), Error);

    /* Damaged ones are not used, whether that is obvious or not, and other tables of that name do no harm. */
    auto change = [&](const std::string & sql) {
        SQLite db(store->dbDir / "db.sqlite", {.mode = SQLiteOpenMode::NoCreate, .useWAL = true});
        db.exec(sql);
    };
    int n = 0;
    for (std::string damage :
         {"update DrvHashesV1 set hash = 'x'",
          "update DrvHashesV1 set hash = '0000000000000000000000000000000000000000000000000000'",
          "drop table DrvHashesV1",
          "drop table if exists DrvHashesV1; create table DrvHashesV1 (drv integer primary key, hash text);"
          "insert into DrvHashesV1 select id, null from ValidPaths",
          "drop table DrvHashesV1; create table DrvHashesV1 (drv integer primary key, hash text check (hash = 'x'))",
          "drop table DrvHashesV1; create table DrvHashesV1 (x)"})
        for (bool isOpen : {false, true}) {
            auto user = makeDrv("user", "5" + std::to_string(n++), {b});
            if (isOpen)
                forget();
            change(damage);
            if (!isOpen)
                forget();
            store->writeDerivation(user);
        }

    change("drop table DrvHashesV1");
    forget();
    store->writeDerivation(user3);
}

TEST_F(LocalStoreDrvHashesTest, featuresAreRequiredEachTime)
{
    auto features = experimentalFeatureSettings.experimentalFeatures.get();
    Finally restore([&]() { experimentalFeatureSettings.experimentalFeatures = features; });
    experimentalFeatureSettings.experimentalFeatures = {Xp::BLAKE3Hashes};

    Derivation fixed;
    fixed.name = "fixed";
    fixed.platform = "x86_64-linux";
    fixed.builder = "/bin/sh";
    fixed.env = {{"out", ""}};
    fixed.outputs.insert_or_assign(
        "out",
        DerivationOutput{DerivationOutput::CAFixed{
            .ca = {.method = ContentAddressMethod::Raw::Flat, .hash = hashString(HashAlgorithm::BLAKE3, "x")}}});
    fillInOutputPaths(fixed, *store);
    auto a = store->writeDerivation(fixed);
    auto b = store->writeDerivation(makeDrv("b", "1", {a}));
    auto user1 = makeDrv("user", "1", {b}), user2 = makeDrv("user", "2", {b});
    forget();
    store->writeDerivation(user1);

    experimentalFeatureSettings.experimentalFeatures = features;
    forget();
    EXPECT_THROW(store->writeDerivation(user2), MissingExperimentalFeature);
}

} // namespace nix
