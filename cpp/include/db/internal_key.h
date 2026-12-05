#pragma once
#include<cstdint>
#include<string>

namespace db {
    enum class ValueType : uint8_t {
        kTypeValue = 0x01,
        kTypeDeletion = 0x02,
    };

    struct InternalKey {
        std::string user_key;
        uint64_t sequence;
        ValueType type;

        // Ordering: user_key ascending; for equal user_key, sequence DESCENDING.
        // This ensures a forward iterator sees the newest version of each user key first.

        bool operator< (const InternalKey& other) const;

        // Serialize: [user_key_len varint][user_key][sequence uint64 LE][type uint8]
        std::string Encode() const;
        static bool Decode(const std::string& bytes, InternalKey* out);

        // The user key plus sequence can be extracted for iteration checks.
        const std::string& ExtractUserKey() const {return user_key;}
    };
} // namespace db