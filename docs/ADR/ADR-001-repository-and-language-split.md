# ADR-001: Repository and Language Split

## Status
Accepted

## Context
The project is a distributed KV store with two distinct responsibilities:
storage internals (durability, file formats, memory layout) and distributed
control plane (Raft, RPC, client HTTP). These have different failure modes
and different natural abstractions.

## Decision
- C++ owns the storage data plane.
- Go owns the distributed control plane and client HTTP.
- One monorepo; the boundary is a versioned gRPC/Protobuf contract in `proto/`.
- A single C++ storage binary serves the local Go node via localhost gRPC.

## Alternatives considered
- **All C++**: Raft in C++ is heavier; gRPC/HTTP ecosystem weaker.
- **All Go**: Storage internals need direct syscall control (fsync,
  rename, directory fsync) and precise memory layout — C++ gives these
  naturally; Go requires CGO or unsafe.
- **Two repos**: loses monorepo atomic commits and a single gRPC contract.
- **CGO instead of gRPC**: couples toolchain; crash isolation lost; boundary
  cost harder to measure.

## Consequences
- Easier: each language in its natural domain; process isolation; measurable
  cross-language boundary.
- Harder: two build systems; gRPC codegen in both languages; the boundary
  contract is a real cost to evolve.
- Invariants: C++ never touches Raft or shard metadata; Go never manipulates
  storage files directly.

## Future work
- TLS on the internal gRPC (Week 20+).
- Sharding changes process topology to one Go node per shard group (v2).