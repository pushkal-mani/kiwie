#include <gtest/gtest.h>
#include <cstdint>
#include "db/internal_key.h"

using namespace db;

TEST(InternalKeyOrdering, SameKeyNewerSortsFirst) {
    InternalKey a{"user", 5, ValueType::kTypeValue};
    InternalKey b{"user", 10, ValueType::kTypeValue};
    EXPECT_TRUE(b < a);
    EXPECT_FALSE(a < b);
}

TEST(InternalKeyOrdering, DifferentKeysAscending) {
    InternalKey a{"user", 5, ValueType::kTypeValue};
    InternalKey c{"alpha", 100, ValueType::kTypeValue};
    EXPECT_TRUE(c < a);
}

TEST(InternalKeyOrdering, SameKeySameSequenceEqualInOrder) {
    InternalKey a{"user", 5, ValueType::kTypeValue};
    InternalKey d{"user", 5, ValueType::kTypeDeletion};
    EXPECT_FALSE(a < d);
    EXPECT_FALSE(d < a);
}

TEST(InternalKeyRoundTrip, BasicValue) {
    InternalKey orig{"user:42", 12345, ValueType::kTypeValue};
    InternalKey dec;
    ASSERT_TRUE(InternalKey::Decode(orig.Encode(), &dec));
    EXPECT_EQ(dec.user_key, "user:42");
    EXPECT_EQ(dec.sequence, 12345u);
    EXPECT_EQ(dec.type, ValueType::kTypeValue);
}

TEST(InternalKeyRoundTrip, EmptyKey) {
    InternalKey orig{"", 0, ValueType::kTypeValue};
    InternalKey dec;
    ASSERT_TRUE(InternalKey::Decode(orig.Encode(), &dec));
    EXPECT_TRUE(dec.user_key.empty());
    EXPECT_EQ(dec.sequence, 0u);
}

TEST(InternalKeyRoundTrip, VarintBoundary127) {
    InternalKey orig{std::string(127, 'a'), 1, ValueType::kTypeValue};
    InternalKey dec;
    ASSERT_TRUE(InternalKey::Decode(orig.Encode(), &dec));
    EXPECT_EQ(dec.user_key.size(), 127u);
}

TEST(InternalKeyRoundTrip, VarintBoundary128) {
    InternalKey orig{std::string(128, 'a'), 1, ValueType::kTypeValue};
    InternalKey dec;
    ASSERT_TRUE(InternalKey::Decode(orig.Encode(), &dec));
    EXPECT_EQ(dec.user_key.size(), 128u);
}

TEST(InternalKeyRoundTrip, MaxSequence) {
    InternalKey orig{"k", UINT64_MAX, ValueType::kTypeValue};
    InternalKey dec;
    ASSERT_TRUE(InternalKey::Decode(orig.Encode(), &dec));
    EXPECT_EQ(dec.sequence, UINT64_MAX);
}

TEST(InternalKeyRoundTrip, Tombstone) {
    InternalKey orig{"k", 42, ValueType::kTypeDeletion};
    InternalKey dec;
    ASSERT_TRUE(InternalKey::Decode(orig.Encode(), &dec));
    EXPECT_EQ(dec.type, ValueType::kTypeDeletion);
}

TEST(InternalKeyDecode, RejectsEmpty) {
    InternalKey out;
    EXPECT_FALSE(InternalKey::Decode("", &out));
}

TEST(InternalKeyDecode, RejectsTruncatedLength) {
    InternalKey out;
    std::string buf;
    buf.push_back(0x05);                       // says "5 bytes follow" but none do
    EXPECT_FALSE(InternalKey::Decode(buf, &out));
}

TEST(InternalKeyDecode, RejectsTruncatedKey) {
    InternalKey out;
    std::string buf;
    buf.push_back(0x05);
    buf += "hello";                            // key complete, but sequence/type missing
    EXPECT_FALSE(InternalKey::Decode(buf, &out));
}

TEST(InternalKeyDecode, RejectsTrailingBytes) {
    InternalKey good{"hello", 1, ValueType::kTypeValue};
    std::string valid = good.Encode();
    valid += "x";                              // one extra byte
    InternalKey out;
    EXPECT_FALSE(InternalKey::Decode(valid, &out));
}

TEST(InternalKeyDecode, RejectsInvalidType) {
    InternalKey good{"hello", 1, ValueType::kTypeValue};
    std::string valid = good.Encode();
    valid.back() = 0x99;                       // corrupt the type byte
    InternalKey out;
    EXPECT_FALSE(InternalKey::Decode(valid, &out));
}