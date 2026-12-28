#include <gtest/gtest.h>

#include "syncbox/db/database_error.hpp"

using syncbox::db::classify_sqlstate;
using syncbox::db::DbErrorKind;
using syncbox::db::is_retryable;

TEST(SqlStateClassification, UniqueViolationIsAConflict) {
    EXPECT_EQ(classify_sqlstate("23505"), DbErrorKind::Conflict);
}

TEST(SqlStateClassification, OtherIntegrityViolations) {
    EXPECT_EQ(classify_sqlstate("23503"), DbErrorKind::Integrity);  // foreign_key_violation
    EXPECT_EQ(classify_sqlstate("23514"), DbErrorKind::Integrity);  // check_violation
    EXPECT_EQ(classify_sqlstate("23502"), DbErrorKind::Integrity);  // not_null_violation
}

TEST(SqlStateClassification, SerializationFailures) {
    EXPECT_EQ(classify_sqlstate("40001"), DbErrorKind::Serialization);
    EXPECT_EQ(classify_sqlstate("40P01"), DbErrorKind::Serialization);  // deadlock_detected
}

TEST(SqlStateClassification, ConnectionFailures) {
    EXPECT_EQ(classify_sqlstate("08000"), DbErrorKind::Connect);
    EXPECT_EQ(classify_sqlstate("08006"), DbErrorKind::Connect);
}

TEST(SqlStateClassification, QueryCanceledIsATimeout) {
    EXPECT_EQ(classify_sqlstate("57014"), DbErrorKind::Timeout);
}

TEST(SqlStateClassification, UnknownStatesFallBackToQuery) {
    EXPECT_EQ(classify_sqlstate("42601"), DbErrorKind::Query);  // syntax_error
    EXPECT_EQ(classify_sqlstate(""), DbErrorKind::Query);
    EXPECT_EQ(classify_sqlstate("X"), DbErrorKind::Query);
}

TEST(RetryClassification, OnlyTransientKindsAreRetryable) {
    EXPECT_TRUE(is_retryable(DbErrorKind::Serialization));
    EXPECT_TRUE(is_retryable(DbErrorKind::Connect));
    EXPECT_TRUE(is_retryable(DbErrorKind::Timeout));
}

TEST(RetryClassification, DeterministicFailuresAreNot) {
    // A conflict will conflict again; an integrity violation is a caller bug.
    EXPECT_FALSE(is_retryable(DbErrorKind::Conflict));
    EXPECT_FALSE(is_retryable(DbErrorKind::Integrity));
    EXPECT_FALSE(is_retryable(DbErrorKind::NotFound));
    EXPECT_FALSE(is_retryable(DbErrorKind::Query));
    EXPECT_FALSE(is_retryable(DbErrorKind::Config));
}
