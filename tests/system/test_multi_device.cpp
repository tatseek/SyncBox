/// @file
/// Several machines against one server (spec 18.3).
///
/// The integration suite already proves two devices agree. What is tested
/// here is what only appears with more than two -- that a change fans out to
/// every device rather than to the next one -- and that the shapes of file
/// the specification names (18.4) survive the round trip unaltered.

#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "syncbox/utilities/path_encoding.hpp"
#include "system_fixture.hpp"

namespace syncbox::testing {
namespace {

class MultiDeviceTest : public SystemTest {
protected:
    void SetUp() override {
        SystemTest::SetUp();
        if (::testing::Test::IsSkipped()) return;
        create_account();
    }
};

// --- fan-out ---------------------------------------------------------------

TEST_F(MultiDeviceTest, AFileReachesEveryOtherDevice) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");
    auto& gamma = join("gamma");

    alpha.write("shared.txt", "one writer, two readers");
    EXPECT_EQ(alpha.sync().uploaded, 1u);

    EXPECT_EQ(beta.sync().downloaded, 1u);
    EXPECT_EQ(gamma.sync().downloaded, 1u);

    EXPECT_EQ(beta.read("shared.txt"), "one writer, two readers");
    EXPECT_EQ(gamma.read("shared.txt"), "one writer, two readers");
}

TEST_F(MultiDeviceTest, AnEditOnOneDeviceReachesTheOtherTwo) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");
    auto& gamma = join("gamma");

    alpha.write("notes.txt", "first");
    alpha.sync();
    beta.sync();
    gamma.sync();

    beta.write("notes.txt", "second, from beta");
    beta.sync();

    alpha.settle();
    gamma.settle();

    EXPECT_EQ(alpha.read("notes.txt"), "second, from beta");
    EXPECT_EQ(gamma.read("notes.txt"), "second, from beta");
}

TEST_F(MultiDeviceTest, ADeleteReachesEveryOtherDevice) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");
    auto& gamma = join("gamma");

    alpha.write("temporary.txt", "here for now");
    alpha.sync();
    beta.sync();
    gamma.sync();
    ASSERT_TRUE(beta.has("temporary.txt"));
    ASSERT_TRUE(gamma.has("temporary.txt"));

    std::filesystem::remove(alpha.at("temporary.txt"));
    EXPECT_EQ(alpha.sync().remote_deleted, 1u);

    beta.settle();
    gamma.settle();

    EXPECT_FALSE(beta.has("temporary.txt"));
    EXPECT_FALSE(gamma.has("temporary.txt"));
}

TEST_F(MultiDeviceTest, ADeviceJoiningLateReceivesEverythingAlreadyThere) {
    auto& alpha = join("alpha");

    alpha.write("one.txt", "1");
    alpha.write("two.txt", "2");
    alpha.write("deep/three.txt", "3");
    alpha.sync();

    // Joins with an empty directory and a cursor at zero, which is the cold
    // start a new machine actually has.
    auto& latecomer = join("latecomer");
    latecomer.settle();

    EXPECT_EQ(latecomer.read("one.txt"), "1");
    EXPECT_EQ(latecomer.read("two.txt"), "2");
    EXPECT_EQ(latecomer.read("deep/three.txt"), "3");
}

TEST_F(MultiDeviceTest, TwoDevicesEditingDifferentFilesDoNotCollide) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    alpha.write("alpha.txt", "written by alpha");
    beta.write("beta.txt", "written by beta");

    alpha.sync();
    beta.settle();
    alpha.settle();

    EXPECT_EQ(alpha.read("beta.txt"), "written by beta");
    EXPECT_EQ(beta.read("alpha.txt"), "written by alpha");
}

// --- the shapes of file the specification names (18.4) ---------------------

TEST_F(MultiDeviceTest, EveryFixtureShapeSurvivesTheRoundTrip) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    // A null byte and every high byte, so anything that treats content as a
    // C string or re-encodes it shows up as a mismatch rather than as luck.
    std::string binary;
    binary.reserve(512);
    for (int repeat = 0; repeat < 2; ++repeat) {
        for (int byte = 0; byte < 256; ++byte) binary.push_back(static_cast<char>(byte));
    }

    const std::string large(300 * 1024, 'L');

    struct Fixture {
        std::filesystem::path path;
        std::string content;
    };
    const std::vector<Fixture> fixtures{
        {"empty.txt", ""},
        {"small.txt", "a small text file"},
        {"binary.dat", binary},
        {"large.bin", large},
        {"with spaces, punctuation & symbols (1).txt", "spaces and punctuation"},
        {"a/b/c/d/nested.txt", "deep in a tree"},
    };

    for (const auto& fixture : fixtures) alpha.write(fixture.path, fixture.content);

    alpha.settle();
    beta.settle();

    for (const auto& fixture : fixtures) {
        EXPECT_TRUE(beta.has(fixture.path)) << fixture.path.generic_string() << " never arrived";
        EXPECT_EQ(beta.read(fixture.path), fixture.content)
            << fixture.path.generic_string() << " arrived with different content";
    }
}

// --- names the active code page cannot represent -------------------------

/// Specification 18.4 asks for a Unicode filename among the fixtures, and
/// this is the test that found why it did not work: paths were converted
/// with `generic_string()`, which narrows to the active code page on
/// Windows and throws on anything it cannot represent. `syncbox-client scan`
/// died with 0xC0000409 on a directory holding a CJK filename.
///
/// Paths now move as UTF-8 in both directions (see
/// syncbox/utilities/path_encoding.hpp), so the round trip is an ordinary
/// one. Kept as its own test rather than folded into the fixture matrix,
/// because a regression here is a crash rather than a wrong byte.
TEST_F(MultiDeviceTest, AFilenameOutsideTheActiveCodePageRoundTrips) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    const std::filesystem::path chinese{std::u8string{u8"\u4e2d\u6587-document.txt"}};
    const std::filesystem::path mixed{std::u8string{
        u8"caf\u00e9/\u0440\u0443\u0441\u0441\u043a\u0438\u0439 \u2014 \u6587\u4ef6.txt"}};

    alpha.write(chinese, "a name the active code page cannot represent");
    alpha.write(mixed, "three scripts and an em dash in one path");

    alpha.settle();
    beta.settle();

    EXPECT_TRUE(beta.has(chinese)) << "the CJK name never arrived";
    EXPECT_EQ(beta.read(chinese), "a name the active code page cannot represent");
    EXPECT_TRUE(beta.has(mixed)) << "the mixed-script path never arrived";
    EXPECT_EQ(beta.read(mixed), "three scripts and an em dash in one path");

    // The name the server stored is the UTF-8 one, not a code-page
    // transliteration: the reverse conversion is what used to write a
    // mangled file without reporting anything.
    auto lease = pool_->acquire();
    ASSERT_TRUE(lease.has_value());
    pqxx::nontransaction transaction{**lease};
    EXPECT_EQ(transaction.query_value<int>("SELECT count(*) FROM files WHERE relative_path = " +
                                           transaction.quote(utilities::generic_utf8(chinese))),
              1);
}

TEST_F(MultiDeviceTest, AnEmptyFileArrivesAsAnEmptyFileAndNotAsAbsent) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    alpha.write("nothing.txt", "");
    alpha.sync();
    beta.settle();

    ASSERT_TRUE(beta.has("nothing.txt"));
    EXPECT_EQ(std::filesystem::file_size(beta.at("nothing.txt")), 0u);
}

TEST_F(MultiDeviceTest, IdenticalContentUnderThreePathsIsStoredOnce) {
    auto& alpha = join("alpha");
    auto& beta = join("beta");

    const std::string content = "the very same bytes";
    alpha.write("first.txt", content);
    alpha.write("second.txt", content);
    alpha.write("nested/third.txt", content);
    alpha.settle();

    beta.settle();
    EXPECT_EQ(beta.read("first.txt"), content);
    EXPECT_EQ(beta.read("second.txt"), content);
    EXPECT_EQ(beta.read("nested/third.txt"), content);

    // Three files, three versions, one blob: deduplication is per user and
    // refcounted (ADR-015), and three paths must not cost three copies.
    auto lease = pool_->acquire();
    ASSERT_TRUE(lease.has_value());
    pqxx::nontransaction transaction{**lease};
    EXPECT_EQ(transaction.query_value<int>("SELECT count(*) FROM files"), 3);
    EXPECT_EQ(transaction.query_value<int>("SELECT count(*) FROM file_versions"), 3);
    EXPECT_EQ(transaction.query_value<int>("SELECT count(*) FROM blobs"), 1);
    EXPECT_EQ(transaction.query_value<int>("SELECT refcount FROM blobs"), 3);
}

}  // namespace
}  // namespace syncbox::testing
