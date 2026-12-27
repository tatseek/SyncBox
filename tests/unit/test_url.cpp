#include <gtest/gtest.h>

#include "syncbox/http/url.hpp"

using syncbox::http::parse_target;
using syncbox::http::percent_decode;
using syncbox::http::split_path;

TEST(PercentDecode, PassesThroughPlainText) {
    EXPECT_EQ(percent_decode("hello"), "hello");
}

TEST(PercentDecode, DecodesEscapes) {
    EXPECT_EQ(percent_decode("a%2Fb"), "a/b");
    EXPECT_EQ(percent_decode("%48%65%6c%6C%6f"), "Hello");
}

TEST(PercentDecode, AcceptsBothHexCases) {
    EXPECT_EQ(percent_decode("%2f"), percent_decode("%2F"));
}

TEST(PercentDecode, PlusIsSpaceOnlyWhenAsked) {
    EXPECT_EQ(percent_decode("a+b", /*plus_is_space=*/false), "a+b");
    EXPECT_EQ(percent_decode("a+b", /*plus_is_space=*/true), "a b");
}

TEST(PercentDecode, RejectsTruncatedEscape) {
    EXPECT_FALSE(percent_decode("%2").has_value());
    EXPECT_FALSE(percent_decode("%").has_value());
    EXPECT_FALSE(percent_decode("abc%").has_value());
}

TEST(PercentDecode, RejectsNonHexEscape) {
    EXPECT_FALSE(percent_decode("%zz").has_value());
    EXPECT_FALSE(percent_decode("%2g").has_value());
}

TEST(PercentDecode, RejectsEncodedNul) {
    // A decoded NUL would truncate every C-string consumer downstream.
    EXPECT_FALSE(percent_decode("a%00b").has_value());
}

TEST(PercentDecode, DecodesMultiByteUtf8AsBytes) {
    // U+00E9 as UTF-8 is 0xC3 0xA9; decoding is byte-level, not text-level.
    const auto decoded = percent_decode("caf%C3%A9");
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->size(), 5u);
    EXPECT_EQ(*decoded, "caf\xC3\xA9");
}

TEST(SplitPath, SplitsOnSlashes) {
    EXPECT_EQ(split_path("/a/b/c"), (std::vector<std::string>{"a", "b", "c"}));
}

TEST(SplitPath, DropsEmptySegments) {
    const std::vector<std::string> expected{"a", "b"};
    EXPECT_EQ(split_path("/a/b/"), expected);
    EXPECT_EQ(split_path("//a//b//"), expected);
    EXPECT_EQ(split_path("a/b"), expected);
}

TEST(SplitPath, RootIsEmpty) {
    EXPECT_TRUE(split_path("/").empty());
    EXPECT_TRUE(split_path("").empty());
}

TEST(ParseTarget, SplitsPathAndQuery) {
    const auto parsed = parse_target("/api/v1/files?cursor=12&limit=50");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->path, "/api/v1/files");
    ASSERT_EQ(parsed->query.size(), 2u);
    EXPECT_EQ(parsed->query[0].first, "cursor");
    EXPECT_EQ(parsed->query[0].second, "12");
    EXPECT_EQ(parsed->query[1].first, "limit");
    EXPECT_EQ(parsed->query[1].second, "50");
}

TEST(ParseTarget, HandlesNoQuery) {
    const auto parsed = parse_target("/healthz");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->path, "/healthz");
    EXPECT_TRUE(parsed->query.empty());
}

TEST(ParseTarget, KeyWithoutValueYieldsEmptyValue) {
    const auto parsed = parse_target("/x?flag");
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->query.size(), 1u);
    EXPECT_EQ(parsed->query[0].first, "flag");
    EXPECT_EQ(parsed->query[0].second, "");
}

TEST(ParseTarget, RepeatedKeysAreBothKept) {
    const auto parsed = parse_target("/x?id=1&id=2");
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->query.size(), 2u);
    EXPECT_EQ(parsed->query[0].second, "1");
    EXPECT_EQ(parsed->query[1].second, "2");
}

TEST(ParseTarget, DecodesQueryValues) {
    const auto parsed = parse_target("/x?path=src%2Fmain.cpp&name=my+file");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->query[0].second, "src/main.cpp");
    EXPECT_EQ(parsed->query[1].second, "my file");
}

TEST(ParseTarget, EncodedSlashInPathIsDecodedNotSplit) {
    // The decoded path keeps the byte; split_path would then treat it as a
    // separator, which is why routing uses the decoded path consistently and
    // path parameters can never contain a slash.
    const auto parsed = parse_target("/files/a%2Fb");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->path, "/files/a/b");
}

TEST(ParseTarget, StripsFragment) {
    const auto parsed = parse_target("/x?a=1#frag");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->path, "/x");
    ASSERT_EQ(parsed->query.size(), 1u);
    EXPECT_EQ(parsed->query[0].second, "1");
}

TEST(ParseTarget, RejectsTargetNotStartingWithSlash) {
    EXPECT_FALSE(parse_target("healthz").has_value());
    EXPECT_FALSE(parse_target("http://evil.example/x").has_value());
    EXPECT_FALSE(parse_target("").has_value());
}

TEST(ParseTarget, RejectsMalformedEscape) {
    EXPECT_FALSE(parse_target("/x%2").has_value());
    EXPECT_FALSE(parse_target("/x?a=%zz").has_value());
}

TEST(ParseTarget, IgnoresEmptyQueryPairs) {
    const auto parsed = parse_target("/x?&a=1&&");
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->query.size(), 1u);
    EXPECT_EQ(parsed->query[0].first, "a");
}
