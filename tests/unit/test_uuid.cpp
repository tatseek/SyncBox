#include <set>

#include <gtest/gtest.h>

#include "syncbox/models/uuid.hpp"

using syncbox::generate_uuid;
using syncbox::is_uuid;
using syncbox::normalize_uuid;

TEST(Uuid, GeneratesCanonicalForm) {
    const auto id = generate_uuid();

    EXPECT_EQ(id.size(), 36u);
    EXPECT_TRUE(is_uuid(id));
    EXPECT_EQ(id[14], '4') << "version nibble must be 4";
    EXPECT_TRUE(id[19] == '8' || id[19] == '9' || id[19] == 'a' || id[19] == 'b')
        << "variant bits must be 10xx, got " << id[19];
}

TEST(Uuid, GeneratesLowercase) {
    const auto id = generate_uuid();
    EXPECT_EQ(id, normalize_uuid(id).value());
}

TEST(Uuid, DoesNotRepeat) {
    // Not a randomness test, just a guard against a generator that is
    // constant or seeded identically every call.
    std::set<std::string> seen;
    for (int i = 0; i < 10000; ++i) seen.insert(generate_uuid());
    EXPECT_EQ(seen.size(), 10000u);
}

TEST(Uuid, AcceptsValidForms) {
    EXPECT_TRUE(is_uuid("11111111-1111-4111-8111-111111111111"));
    EXPECT_TRUE(is_uuid("AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE"));
}

TEST(Uuid, RejectsMalformed) {
    EXPECT_FALSE(is_uuid(""));
    EXPECT_FALSE(is_uuid("not-a-uuid"));
    EXPECT_FALSE(is_uuid("11111111111141118111111111111111"));     // No dashes.
    EXPECT_FALSE(is_uuid("11111111-1111-4111-8111-11111111111"));  // One short.
    EXPECT_FALSE(is_uuid("11111111-1111-4111-8111-1111111111111"));
    EXPECT_FALSE(is_uuid("1111111g-1111-4111-8111-111111111111"));  // Non-hex.
    EXPECT_FALSE(is_uuid("11111111_1111_4111_8111_111111111111"));  // Wrong separator.
}

TEST(Uuid, RejectsSqlInjectionShapedInput) {
    // The point of validating before SQL: a path parameter reaches a query.
    EXPECT_FALSE(is_uuid("' OR 1=1 --"));
    EXPECT_FALSE(is_uuid("11111111-1111-4111-8111-111111111111; DROP TABLE users"));
}

TEST(Uuid, NormalizeLowercasesAndValidates) {
    const auto normalized = normalize_uuid("AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE");
    ASSERT_TRUE(normalized.has_value());
    EXPECT_EQ(*normalized, "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee");

    EXPECT_FALSE(normalize_uuid("nope").has_value());
}
