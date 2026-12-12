# InternalKey

## Purpose

`InternalKey` is the storage-engine key. The user API sees opaque byte
keys; the engine sees `(user_key, sequence, type)` because the LSM tree
must hold multiple versions of the same user key and distinguish values
from tombstones.

It is **not** a transaction key. There is no snapshot isolation, no MVCC
visibility window. The `sequence` field is a storage version, used only to
resolve which entry is newest at read time. The value comes from the Raft
log index when the entry was applied (see `StorageEngine::Apply`).

## Contract

- **Ordering.** `operator<` establishes a strict weak ordering. Required by
  the MemTable's `SkipList` and by SSTable sort/merge. Semantics in
  "Ordering invariant" below.
- **Immutability after construction.** An `InternalKey` is a value. No
  field is modified after construction; no mutating methods exist. The
  MemTable stores copies, never references — a caller can reuse its
  `InternalKey` without affecting the stored entry.
- **Round-trip.** `Decode(Encode(k)) == k` for any `k` whose `user_key`
  is ≤ 4 KiB, `sequence` fits in `uint64_t`, and `type` is `kTypeValue`
  or `kTypeDeletion`. Larger keys and unknown types are rejected at the
  WAL boundary (see `StorageEngine::Apply`).

## On-disk format

    [length as varint][user_key bytes][sequence 8 LE bytes][type 1 byte]

Written by `Encode`, read by `Decode`. This is a **durable format** —
changing it requires a migration or a version bump in the SSTable/WAL
format, not just a code change.

| Field | Encoding | Why |
|---|---|---|
| `length` | varint | Short keys cost 1 byte, not 8 |
| `user_key` | raw bytes | May contain embedded nulls |
| `sequence` | 8 bytes little-endian | Endianness-safe on any CPU |
| `type` | 1 byte | `ValueType` is `enum class : uint8_t` |

## Ordering invariant

`operator<` orders by `user_key` **ascending**, then `sequence`
**descending**.

    (user, 15)  ← newest
    (user, 10)
    (user, 5)   ← oldest

The read path does a forward seek to the first entry ≥ `(user_key, +inf)`.
With descending sequence, that lands on the newest version immediately. If
sequence were ascending, the newest version would be the *last* entry in
the key's range; every read would scan to the end of the range to find it.
At millions of updates per key, that turns O(1) into O(versions) per
lookup.

This is the design decision that makes the read path work. Do not invert it.

## Corruption policy

`Decode` returns `false` on any inconsistency. The caller treats `false` as
corruption and refuses to open the database.

Rejected inputs:

- Varint truncated (buffer ends mid-length).
- `key_length` exceeds remaining bytes — without this check, a corrupt
  length pulls the read past the buffer.
- Fewer than 8 bytes for the sequence.
- Missing type byte.
- Type byte is not a known `ValueType` value — `static_cast<ValueType>`
  accepts any byte; the explicit check refuses it.
- Trailing bytes after the type — the input is not a single `InternalKey`.

Partial success is never allowed. A `false` return means `*out` was not
written; a `true` return means `*out` holds the complete decoded key.

## Design notes

**Sequence = Raft index, not a local counter.** The sequence is assigned by
`StorageEngine::Apply` from the Raft log index, not from a locally
incremented counter. This guarantees that every replica resolves versions
in exactly the committed order. A local counter would drift across
replicas and cause divergent reads.

**`uint8_t` underlying type on `ValueType`.** 1 byte on disk; matches the
WAL payload layout (§6.6.1 of `Project DB.md`). Do not change to `int` —
it grows every SSTable entry by 3 bytes.

**`0x01`/`0x02` not `0`/`1`.** `0x00` is the zeroed-memory value. Making
it invalid means a truncated record or uninitialized buffer is detected as
corruption, not misread as `kTypeValue`.

**`const std::string&` return on `ExtractUserKey`.** No copy on the hot
path (Bloom filter probe, comparator). The `const` prevents callers from
mutating the key through the reference and breaking the SkipList's sorted
invariant.

**No `operator==`.** The read path compares only with `<`. Equality is
"neither `<` the other," which the SkipList handles. If a future test
needs `==`, add it then — not speculatively.

## Changing this file

The on-disk format is a contract between three subsystems:

1. **WAL** — writes `InternalKey` bytes as part of the `kRaftApply`
   payload.
2. **SSTable** — stores `InternalKey` bytes in data blocks and index
   blocks.
3. **Recovery** — reads both back and reconstructs the MemTable.

Any change to `Encode` or `Decode` requires:

- A corresponding change in **both** — they are one format, not two.
- A format version bump if the change is not backward-compatible. The
  SSTable footer already has a `format_version` field for this.

If you add a new field (e.g., for future MVCC), append it to the end of
the format so older readers can ignore the trailing bytes — but only after
deciding whether the format version needs to change.