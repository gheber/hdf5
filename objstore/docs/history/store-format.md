# Milestone M1 Specification: Local Object Store and Experimental Object Formats

> **Historical archive.** This is the original `store-format.md` as it stood before the
> documentation was rewritten. It is kept for the record and is not maintained.
> For current information, read [the current store-format.md](../store-format.md).
> Links to the other archived guides stay inside this `history/` directory.

This document specifies milestone M1 ("Local store") of the HDF5 object-store
virtual file driver proof-of-concept under `objstore/`. It defines the C++23
storage abstraction, the POSIX local directory backend, the experimental binary
encodings for packs, radix nodes, commits and branch refs, the read-time
integrity rules, the CMake build restructuring, and the CTest verification
suite.

All encodings in this document are experimental (`poc/CHARTER.md:7,171-174`).
No wire-format compatibility is promised across prototypes
(`poc/CHARTER.md:174,246`). Citations to `poc/CHARTER.md` and `sections/*.tex`
refer to the governing experiment repository `object-store-vfd-rfc`
(`poc/CHARTER.md:8-10`). Where the charter and RFC leave an encoding or
operational detail open, this document marks the choice explicitly as an M1
design choice.

---

## 1. Scope and non-goals

### 1.1 M1 scope

M1 delivers an HDF5-independent C++23 library (`objstore_store`) and CTest
suite that:

1. Define the abstract object-store interface (`object_store_t`) used by upper
   layers for immutable lineage object creation, immutable object metadata
   queries, byte-range reads, external base-object metadata and byte-range
   reads, branch ref reads, and conditional branch ref updates
   (`poc/CHARTER.md:132-137,192`).
2. Implement the local directory backend (`local_store_t`) on POSIX disk with
   `fsync`-durable atomic object creation, cross-process `If-None-Match: *` ref
   creation, and cross-process `If-Match` conditional ref replacement using
   permanently non-reusable stored version tokens (`poc/CHARTER.md:132-141,192`;
   `sections/publication.tex:168-175`).
3. Encode, write, reopen after process exit, range-read, and decode immutable
   native packs (`packs/<id>`), radix nodes (`nodes/<id>`), and commits
   (`commits/<id>`), plus conditional branch refs (`refs/<branch>`)
   (`poc/CHARTER.md:170-174,192`; `sections/design.tex:124-141`).
4. Enforce storage-object integrity on native and external base objects:
   distinguish missing (`not_found`), truncated or out-of-range (`short_object`),
   and corrupted (`corrupt`) objects without ever returning partial or fallback
   bytes (`poc/CHARTER.md:67,192`; `sections/design.tex:195-203`;
   `sections/evaluation.tex:55-57`).
5. Bind external base objects by exact byte size plus store-relative key (and
   optional store version), enforce the byte-size check on every base access,
   keep zero-copy trust as the default, and verify an optional recorded SHA-256
   digest when verification is enabled (`poc/CHARTER.md:67-68,192`;
   `sections/design.tex:143-146,198-203`; `sections/evaluation.tex:102-104`).
6. Restructure `objstore/CMakeLists.txt` so `objstore_store` and all M1 tests
   configure, build and pass with no HDF5 installation present, while
   preserving `objstore_probe` and all 11 M0 tests unchanged when HDF5 is
   enabled (`poc/CHARTER.md:126-128,191-192`).

### 1.2 Non-goals (explicitly out of scope for M1)

The following belong to later milestones or sit outside the experiment and must
not be implemented in M1:

- **M2 (Storage engine):** Logical-to-physical radix-tree traversal, logical
  read-precedence resolution (session overlay, shrink masks, committed map,
  `base_limit`, `[EOF, EOA)` zero fill), no-fallback logical page-map read
  rules, dirty-page staging, `EOA != EOF` publication gating, and standalone
  `.h5` export (`poc/CHARTER.md:65-68,70,193`).
- **M3 (Native HDF5 VFD integration):** Connecting `objstore_store` or the M2
  engine to HDF5 VFD callbacks (`poc/CHARTER.md:69,194`). HDF5 sources outside
  `objstore/` remain unmodified (`poc/CHARTER.md:4-5,126-129`).
- **M4 (Onion v1 compatibility):** Importing `.h5.onion` sidecars, external
  sidecar pack bindings (`external_pack_count > 0`, `pack_source_t::external_pack`),
  and sidecar error classification (`poc/CHARTER.md:71,192,195`).
- **M5 (Intent journal and fault-injecting emulator):** The caller-owned local
  detached intent journal, `reconcile` and `retry_exact` workflows, the
  object-store emulator with injected receipt/HTTP/timeout faults, and the RFC
  test 10 reusable-token probe (`poc/CHARTER.md:72,75-122,142-149,179-185,196`).
- **M6 (Adaptive mapping):** 1 MiB extent slots (`slot_kind_t::extent`),
  promotion, and demotion (`poc/CHARTER.md:73,161-169,197`).
- **M7 (S3 backend):** Remote object-store transport and writable backend
  qualification (`poc/CHARTER.md:150-158,198`).
- **Out of experiment:** Garbage collection, branch merging, SWMR, MPI,
  cross-file transactions, external links, virtual datasets, commit signing,
  and wire-format stability (`poc/CHARTER.md:177-178,244-247`).

### 1.3 Summary of architectural decisions

Each core M1 design decision and its single-sentence rationale:

1. **Object interface (`object_store_t`):** Use a pure virtual C++23 interface
   returning `std::expected<T, error_t>` with disjoint `errc_t` codes and a
   four-state `cas_outcome_t` so the M1 local backend, M5 fault-injecting
   emulator, and M7 S3 adapter share one contract without exposing POSIX calls
   to engine code.
2. **Local directory layout and durability:** Store lineage objects under
   `<lineage_root>/{packs,nodes,commits,refs}` alongside internal `.tmp/`,
   `.meta/` and `.lock` paths, staging every write via `write` + `fsync` in
   `.tmp/` before `link` or `rename` + directory `fsync` — and enforcing
   file-and-directory durability on idempotent object hits and ref recovery
   barriers — so no operation returns success, a body, or a token before its
   bytes and directory entries are durable.
3. **Binary encodings and page checksums:** Use fixed-endian (little-endian)
   version-1 headers with magic bytes, zero-checked reserved fields, whole-object
   SHA-256 keys, and a trailing 4-byte CRC-32C table per pack so page payloads
   stay contiguous at stride $S$ (`sections/design.tex:414-415,501-503`) while
   avoiding 100% checksum space overhead on 32-byte pages.
4. **Ref token and race resolution:** Store head `(C, g, i)` in an 80-byte
   CRC-protected ref body and compare an opaque, durable monotonic version token
   in `<lineage_root>/.meta/tokens/<branch>` under `flock(LOCK_EX)` (with one
   `local_store_t` per process and an `O_CLOEXEC` lock descriptor never used
   across `fork`) so tokens never repeat across updates, process restarts, or
   identical-body ABA writes.
5. **Read-time integrity ordering:** Enforce effective per-class byte-size
   ceilings (`min(max_size, class_max(kind))` for immutable objects and `80`
   bytes for refs, returning `corrupt`) before allocating full-object buffers,
   and check existence (`not_found`) before authenticated byte-length bounds
   (`short_object`) and before content digests or field invariants (`corrupt`)
   so oversized objects cannot exhaust memory and truncated objects are never
   misclassified as hash mismatches.
6. **SHA-256 and checksum implementation:** Link system OpenSSL 3.5.5
   (`OpenSSL::Crypto`, verified present at `/usr/include/openssl/evp.h` and
   `/usr/lib/x86_64-linux-gnu/libcrypto.so.3`) privately for SHA-256 and CSPRNG
   IDs, paired with an internal table-driven CRC-32C function so the build needs
   no third-party source vendoring and only one system library.
7. **Source layout and CMake gating:** Isolate all M1 headers and sources in
   `objstore_store` (`include/objstore/*.hpp`, `src/*.cpp`, `tests/store/*.cpp`)
   and gate `objstore_probe` behind `OBJSTORE_WITH_HDF5` (`AUTO`/`ON`/`OFF`) so
   M1 builds without HDF5 while existing M0 commands still run all 11 probe
   tests.
8. **Atomic lineage creation and `.tmp/` retention:** Commit new lineage
   creation without taking a lock by installing `<lineage_root>/.meta/token_seq`
   via one no-replace `link(2)` after idempotently creating layout directories
   (treating `EEXIST` on `link(2)` as another concurrent opener winning,
   returning `not_found` only when neither `.meta/token_seq` nor data entries
   exist with `create_if_missing == false`, and returning `corrupt` whenever
   data entries exist without `.meta/token_seq`), making every successful open
   call `make_lineage_durable()` (`fsync_dir` on `.meta`, `<lineage_root>` and
   its parent) before it returns, while performing no automatic `.tmp/`
   cleanup in M1 so concurrent openers and lock-free `put_immutable` staging
   never race and no store is returned before the counter is durable.
9. **Durable immutable-object reads:** Call `fsync_dir` on the object's kind
   directory before every successful `get_immutable`, `get_immutable_range`,
   and `stat_immutable` returns (one directory sync per successful call, with
   no flag and no caching; a sync failure is `io_error`, and `ENOENT` on a
   layout directory is `corrupt`) because a flag set by an earlier sync cannot
   cover objects that another process links later.
10. **External root binding and ancestry check:** Open `external_root` once at
    `local_store_t::open` with `O_RDONLY | O_DIRECTORY | O_CLOEXEC` (following
    symlinks only for the root itself), retain that descriptor for the store's
    lifetime for `O_NOFOLLOW` component-by-component `openat` resolution, and
    enforce disjointness from `lineage_root` by walking `openat("..")` ancestors
    in both directions via `st_dev`/`st_ino` (`invalid_argument` on overlap,
    without `weakly_canonical`), repeating both checks against a retained
    `O_NOFOLLOW` descriptor of `lineage_root` after the creation path creates
    it, so external reads remain pinned to the opened root directory across
    path renames or symlink swaps.
11. **Ref body size bounds:** Reject any `put_ref` body larger than `80` bytes
    with `invalid_argument` (`failed_pre_cas`) before staging, and report any
    stored ref larger than `80` bytes as `corrupt` in the common ref barrier so
    oversized ref payloads cannot be written through raw store calls or trigger
    unbounded reads on recovery or inspection.

---

## 2. Object interface

Engine and typed codec-I/O code (`store_io.cpp`, and M2+ engine files) must
interact with lineage objects, refs and pinned external bases exclusively
through `objstore::object_store_t` (`poc/CHARTER.md:134-137`). Calling POSIX
file, directory or lock APIs outside backend adapters (`local_store.cpp`) is
forbidden (`poc/CHARTER.md:135-137`).

### 2.1 Error and outcome codes (`include/objstore/error.hpp`)

*(M1 design choice, structured to satisfy `poc/CHARTER.md:67,72,192` and
`sections/publication.tex:184-205`.)*

```cpp
#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace objstore {

enum class errc_t : std::uint8_t {
    ok = 0,
    not_found,           // Object key or branch ref does not exist.
    short_object,        // Object is truncated below header/declared/bound size,
                         // or requested [offset, offset + len) exceeds object size.
    corrupt,             // Magic, version, reserved bits, field bounds, excess
                         // trailing bytes, CRC-32C, SHA-256, or receipt mismatch.
    precondition_failed, // Known first-send conditional write refusal (412).
    conflict,            // Immutable create found existing key with different bytes.
    uncertain,           // Conditional write outcome unknown (ambiguous local commit/post-commit failure, or timeout/5xx/409/retry 412).
    unsupported,         // Capability absent on this backend (e.g., external version on local disk).
    invalid_argument,    // Malformed key/branch syntax, overflow, or invalid caller parameter.
    io_error             // OS, filesystem, permission, lock, or transport failure.
};

enum class cas_outcome_t : std::uint8_t {
    ok = 0,         // Conditional write landed; new version_token is valid.
    lost,           // Definite precondition failure; ref was not modified by this call.
    unknown,        // Indeterminate; ref may or may not have changed.
    failed_pre_cas  // Failed before conditional commit point; ref was not modified.
};

struct error_t {
    errc_t      code = errc_t::io_error;
    std::string message;
};

template <class T>
using result_t = std::expected<T, error_t>;

std::string_view to_string(errc_t code) noexcept;
std::string_view to_string(cas_outcome_t outcome) noexcept;

} // namespace objstore
```

Every `result_t<T>` error path in `object_store_t` and `store_io.hpp` returns an
`error_t` (`std::unexpected(error_t{...})`), while conditional ref write methods
(`object_store_t::put_ref`, and `create_ref` / `advance_ref` in `store_io.hpp`)
return an explicit four-state outcome struct (`put_ref_result_t` /
`write_ref_result_t`) pairing `cas_outcome_t` with `errc_t` and `message` so
callers cannot conflate definite CAS loss, pre-commit failure, and indeterminate
commit outcomes. On error, typed read helpers return no data buffer; ranged
reads taking an output `std::span<std::byte>` make no validity promise for
buffer contents when returning an error (`poc/CHARTER.md:67`).

### 2.2 Hash and identifier types (`include/objstore/hash.hpp`)

```cpp
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "objstore/error.hpp"

namespace objstore {

using sha256_t = std::array<std::uint8_t, 32>;
using id128_t  = std::array<std::uint8_t, 16>;

bool is_all_zero(std::span<const std::uint8_t> bytes) noexcept;

// SHA-256 over arbitrary bytes (backed by OpenSSL EVP).
// Returns errc_t::io_error if OpenSSL EVP digest initialization or hashing fails.
result_t<sha256_t>    sha256(std::span<const std::byte> data) noexcept;
result_t<std::string> sha256_hex(std::span<const std::byte> data);

// Strictly lowercase hexadecimal conversions. Uppercase characters are rejected
// with errc_t::invalid_argument (`poc/CHARTER.md:170-171`; `sections/design.tex:124-126`).
bool               is_lower_hex64(std::string_view text) noexcept;
result_t<sha256_t> parse_hex64(std::string_view hex) noexcept;
std::string        format_hex64(const sha256_t &digest);

result_t<id128_t>  parse_hex32(std::string_view hex) noexcept;
std::string        format_hex32(const id128_t &id);

// Mints a non-zero 128-bit random identifier via OpenSSL RAND_bytes.
// Retries if all 16 bytes draw 0x00; returns io_error if CSPRNG fails.
result_t<id128_t>  mint_id128() noexcept;

// CRC-32C (Castagnoli, polynomial 0x1EDC6F41 / reflected 0x82F63B78,
// initial value 0xFFFFFFFF, final XOR 0xFFFFFFFF).
// Test vector: ASCII "123456789" -> 0xE3069283.
std::uint32_t crc32c(std::span<const std::byte> data) noexcept;

} // namespace objstore
```

`sha256` and `sha256_hex` check every OpenSSL EVP return code (`EVP_Digest` or
`EVP_MD_CTX_new` / `EVP_DigestInit_ex` / `EVP_DigestUpdate` /
`EVP_DigestFinal_ex`) and return `std::unexpected(error_t{errc_t::io_error, ...})`
on failure rather than aborting or returning a zeroed digest:

- Callers returning `result_t<T>` (`put_immutable`, `get_ref`,
  `read_or_repair_tok`, and `store_io` readers and writers) propagate the
  `errc_t::io_error` `error_t` directly without mutating store state or
  returning partial data.
- `put_ref` computes `sha256(body)` before reaching the conditional commit
  point (`link` or `rename` on `refs/<branch>`); if `sha256` fails there (or
  inside pre-commit `read_or_repair_tok`), `put_ref` cleans up any staged
  temporary file and returns
  `put_ref_result_t{ .outcome = cas_outcome_t::failed_pre_cas, .err = errc_t::io_error, .version_token = "", .message = ... }`.

### 2.3 Abstract store contract (`include/objstore/object_store.hpp`)

Native lineage objects are partitioned into the three immutable classes of
`sections/design.tex:128-141` (`packs/<id>`, `nodes/<id>`, `commits/<id>`) and
mutable conditional branch heads (`refs/<branch>`). External pinned objects
(base `.h5` files in M1; `.h5.onion` sidecars in M4) reside outside the lineage
prefix (`sections/design.tex:143-145`) and expose read-only metadata and range
operations (`sections/publication.tex:164-165,270`).

```cpp
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/hash.hpp"

namespace objstore {

enum class immutable_kind_t : std::uint8_t {
    pack   = 0, // packs/<id>
    node   = 1, // nodes/<id>
    commit = 2  // commits/<id>
};

std::string_view kind_prefix(immutable_kind_t kind) noexcept; // "packs", "nodes", "commits"

struct external_ref_t {
    std::string key;     // Store-relative external key, e.g. "bases/sample.h5". Required.
    std::string version; // Optional exact store version (empty on unversioned local disk).
};

struct object_meta_t {
    std::uint64_t size = 0;
    std::string   version;
};

struct put_receipt_t {
    std::string   key;             // e.g. "packs/<hex64>"
    std::string   version;         // Empty when store does not version immutable keys
    std::uint64_t size    = 0;     // Stored byte count
    sha256_t      sha256  = {};    // Content digest computed by backend for receipt verification
    bool          created = false; // true if newly created; false if identical bytes existed
};

struct ref_object_t {
    std::vector<std::byte> body;          // Raw serialized ref payload H
    std::string            version_token; // Opaque conditional token E; compare by equality only
};

struct if_none_match_star_t {};

struct if_match_t {
    std::string expected_token; // Non-empty opaque token E0 from prior get_ref / put_ref
};

using ref_condition_t = std::variant<if_none_match_star_t, if_match_t>;

struct put_ref_result_t {
    cas_outcome_t outcome = cas_outcome_t::failed_pre_cas;
    errc_t        err     = errc_t::io_error;
    std::string   version_token; // Populated iff outcome == cas_outcome_t::ok
    std::string   message;
};

struct store_capabilities_t {
    bool writable_refs              = false;
    bool non_reusable_tokens        = false;
    bool supports_external_versions = false;
};

// Key and name syntax validators (M1 design choices):
// - Native immutable id: exactly 64 lowercase ASCII hex chars [0-9a-f]{64}.
// - Branch name: 1..255 ASCII chars from [A-Za-z0-9._-], first char != '.'.
//   Single path segment (no '/', '\\', or NUL).
// - External key: 1..4096 UTF-8 bytes, no NUL, no '\\', must not start or end
//   with '/', must not contain "//", and no segment may be "." or "..".
result_t<void> validate_object_id(std::string_view id) noexcept;
result_t<void> validate_branch_name(std::string_view branch) noexcept;
result_t<void> validate_external_key(std::string_view key) noexcept;

class object_store_t {
public:
    virtual ~object_store_t() = default;

    virtual store_capabilities_t capabilities() const noexcept = 0;

    // Creates <kind>/<id> if absent. If <kind>/<id> already exists with identical
    // bytes, succeeds with created == false. If it exists with different bytes,
    // fails with errc_t::conflict without modifying the stored object.
    virtual result_t<put_receipt_t> put_immutable(immutable_kind_t           kind,
                                                  std::string_view           id,
                                                  std::span<const std::byte> data) = 0;

    // Returns byte size (and version if applicable) of <kind>/<id>, or not_found.
    virtual result_t<object_meta_t> stat_immutable(immutable_kind_t kind,
                                                   std::string_view id) = 0;

    // Reads the entire immutable object <kind>/<id> after checking its stored
    // size against the effective limit min(max_size, class_max(kind)). Fails
    // with not_found if absent, corrupt if stored size >
    // min(max_size, class_max(kind)) (before allocating or reading),
    // short_object on concurrent truncation during read, or io_error.
    virtual result_t<std::vector<std::byte>> get_immutable(immutable_kind_t kind,
                                                           std::string_view id,
                                                           std::uint64_t    max_size) = 0;

    // Reads exact byte range [offset, offset + out.size()) of <kind>/<id>.
    // Fails with:
    //   - invalid_argument if id is malformed or offset + out.size() overflows uint64_t;
    //   - not_found if <kind>/<id> does not exist;
    //   - short_object if offset > object_size or out.size() > object_size - offset.
    virtual result_t<void> get_immutable_range(immutable_kind_t     kind,
                                               std::string_view     id,
                                               std::uint64_t        offset,
                                               std::span<std::byte> out) = 0;

    // Read-only metadata and exact byte-range read for external base/sidecar objects.
    virtual result_t<object_meta_t> stat_external(const external_ref_t &ext) = 0;

    virtual result_t<void> get_external_range(const external_ref_t &ext,
                                              std::uint64_t         offset,
                                              std::span<std::byte>  out) = 0;

    // Atomically reads serialized ref body H and its current version token E.
    // Fails with not_found if refs/<branch> does not exist, or corrupt if the
    // stored ref body exceeds the 80-byte ref class maximum.
    virtual result_t<ref_object_t> get_ref(std::string_view branch) = 0;

    // Conditionally creates (if_none_match_star_t) or replaces (if_match_t)
    // refs/<branch>. Rejects a malformed branch, an empty body, a body over
    // 80 bytes, or an empty expected_token with
    // {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument} before staging,
    // and fails with {cas_outcome_t::failed_pre_cas, errc_t::corrupt} if a
    // stored ref exceeds 80 bytes. Never retries automatically
    // (`sections/publication.tex:156,203`).
    virtual put_ref_result_t put_ref(std::string_view           branch,
                                     std::span<const std::byte> body,
                                     const ref_condition_t     &cond) = 0;
};

} // namespace objstore
```

To prevent oversized or sparse corrupt files from triggering unbounded memory
allocation, whole-object readers reject any stored object larger than its M1
class maximum (`class_max(kind)` for immutable objects; `80` B for refs) with
`errc_t::corrupt` **before** allocating a buffer or reading payload bytes:

- **Pack (`packs/<id>`):** `301,989,952` B (`64 + 8,388,608 * (32 + 4)`).
- **Node (`nodes/<id>`):** `12,320` B (`32 + 256 * 48`).
- **Commit (`commits/<id>`):** `9,659` B (`176 + 9,479 + 4`).
- **Ref body (`refs/<branch>`):** `80` B.

The backend exposes the raw stored byte length first through `stat_immutable`
(without applying a ceiling) and enforces the effective ceiling
`min(max_size, class_max(kind))` inside `get_immutable(kind, id, max_size)`
before allocation, rejecting any stored object above that effective limit with
`errc_t::corrupt`. Because refs have a single fixed class maximum (`80` B) and
no separate `stat_ref` call, `put_ref` rejects any caller-supplied `body` over
`80` B with `{cas_outcome_t::failed_pre_cas, errc_t::invalid_argument}` before
staging, and the common ref barrier shared by `get_ref` and `put_ref` reports
any stored `refs/<branch>` larger than `80` B as `errc_t::corrupt`
(`{cas_outcome_t::failed_pre_cas, errc_t::corrupt}` in `put_ref`) before
allocating or reading it.

---

---

## 3. Local directory backend

### 3.1 On-disk directory layout

*(M1 design choice implementing `poc/CHARTER.md:132-141` and
`sections/design.tex:128-145`.)*

`local_store_t` takes a `local_store_config_t`:

```cpp
struct local_store_config_t {
    std::filesystem::path lineage_root;              // Required: directory for this lineage
    std::filesystem::path external_root;             // Required: root for external keys (must be
                                                     // non-empty and disjoint from lineage_root)
    bool                  create_if_missing = true;  // Create lineage_root layout if absent
};
```

Under `<lineage_root>/`, the backend maintains:

```text
<lineage_root>/
  .lock                     # Empty regular file held open (O_CLOEXEC) for flock(2)
  .tmp/                     # Same-filesystem staging for atomic link/rename; no sweep
    tmp.<pid>.<seq>          # May remain after a crash or failed cleanup
  .meta/                    # Backend-private conditional-token persistence
    token_seq               # 20-byte monotonic uint64_t token counter record
    tokens/
      <branch>              # 60-byte token binding record for refs/<branch>
  packs/
    <id>                    # Immutable native pack (<id> = 64-char lowercase hex SHA-256)
  nodes/
    <id>                    # Immutable radix node (<id> = 64-char lowercase hex SHA-256)
  commits/
    <id>                    # Immutable commit descriptor (<id> = 64-char lowercase hex SHA-256)
  refs/
    <branch>                # Serialized 80-byte ref head H = (C, g, i)
```

Storing per-branch token bindings at `<lineage_root>/.meta/tokens/<branch>` with
no filename suffix ensures that every valid branch name (`1..255` ASCII bytes;
section 2.3) fits within POSIX `NAME_MAX` (`255`).

**Process model (one store per process):** A `local_store_t` instance (and its
internal `.lock` file descriptor) belongs to a single process and must **not**
be used after `fork(2)` in either the parent or the child process, because
`flock(2)` locks attach to the open file description and would otherwise be
shared across `fork(2)`. Each process must open its own `local_store_t`. The
`.lock` descriptor is opened with `O_CLOEXEC`. Multi-process tests that `fork`
must open `local_store_t` in the child after `fork` (or after `execv`).

**Lineage pathname stability:** The lineage root pathname must resolve to the
same directory for the lifetime of the store. `local_store_t` saves the validated
`(st_dev, st_ino)` from `open`, not the lineage root descriptor. Native operations
reopen the root and use the checked descriptor for lineage I/O. A missing root
is `corrupt`; a different identity is `io_error`. Ref operations also verify
`.lock` after acquiring `LOCK_EX` (section 3.4).

External objects referenced by `external_ref_t{key, version}` resolve to
`<external_root>/<key>`, completely outside `<lineage_root>/`
(`sections/design.tex:143-144`). Because POSIX directories do not retain
historical versions per path, `local_store_t::capabilities()` returns
`{ .writable_refs = true, .non_reusable_tokens = true, .supports_external_versions = false }`,
and `stat_external` / `get_external_range` return `errc_t::unsupported` whenever
`!ext.version.empty()`. Every file opened for object, metadata, or ref reading
is opened with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` and must satisfy
`S_ISREG(st.st_mode)` and `st.st_size >= 0` via `fstat(fd)`; symlinks and
non-regular files (directories, FIFOs, sockets, device nodes) fail with
`errc_t::io_error`.

**Directory and file modes:** All directories created by `local_store_t` use
mode `0755` (masked by the process `umask`), and all regular files created by
`local_store_t` (`.lock` and staged files under `.tmp/`) use mode `0644`
(masked by the process `umask`).

At `local_store_t::open(cfg)`:

1. **Validate required, disjoint roots (and bind `external_root_fd_`):**
   - Require `!cfg.lineage_root.empty()` and `!cfg.external_root.empty()`; if
     either is empty, return `errc_t::invalid_argument` (there is no default for
     `external_root`).
   - Probe `cfg.lineage_root` with `lstat`: if it exists and is not a real
     directory (`!S_ISDIR(st.st_mode)`, including any symlink `S_ISLNK`), return
     `errc_t::io_error`; if `lstat` fails with an `errno` other than `ENOENT`,
     return `errc_t::io_error`.
   - Open `cfg.external_root` once with `O_RDONLY | O_DIRECTORY | O_CLOEXEC`
     (following symlinks only for the root itself; returning `errc_t::io_error`
     if `open` or `fstat` fails), and retain the descriptor as
     `external_root_fd_` for the `local_store_t` instance's lifetime (closing it
     on destruction, or before returning if any subsequent step of `open`
     fails). Check disjointness between `cfg.lineage_root` and
     `external_root_fd_` by comparing `(st_dev, st_ino)` identities while
     walking up to the filesystem root (`parent.st_dev == cur.st_dev &&
     parent.st_ino == cur.st_ino`) with
     `openat(fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC)` + `fstat` from each
     root (`std::filesystem::weakly_canonical` is not used):
     - Walk upward from `cfg.lineage_root` (opened with
       `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` when `cfg.lineage_root`
       exists, or — when `lstat(cfg.lineage_root)` failed with `ENOENT` — from
       the deepest existing ancestor directory of `cfg.lineage_root`, starting
       at its parent directory or `"."` for a single relative segment; returning
       `errc_t::io_error` if opening or `fstat`ing an ancestor fails with a
       non-`ENOENT` `errno` or encounters a missing prefix before a `".."`
       segment): if `external_root_fd_`'s `(st_dev, st_ino)` equals the starting
       directory or any visited ancestor, close temporary descriptors and
       `external_root_fd_` and return `errc_t::invalid_argument`.
     - Walk upward from `external_root_fd_` with
       `openat(fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC)` + `fstat`: if
       `cfg.lineage_root` exists (both walks run again in lineage-open step 3
       after the `mkdir` of `cfg.lineage_root`) and its `(st_dev, st_ino)`
       equals `external_root_fd_` or any ancestor visited from
       `external_root_fd_`, close temporary descriptors and `external_root_fd_`
       and return `errc_t::invalid_argument`. Any `openat` or `fstat` failure
       during either walk closes temporary descriptors and `external_root_fd_`
       and returns `errc_t::io_error`.
2. **Open existing lineage or atomically create a new lineage:**
   The commit point that makes a lineage exist is one no-replace `link(2)` of
   the counter file `<lineage_root>/.meta/token_seq`. No lock is involved in
   creation. "Data entries" below means any entry (other than `.` and `..`) in
   `refs/`, `.meta/tokens/`, `packs/`, `nodes/`, or `commits/`. Only the first
   install of `.meta/token_seq` uses `link(2)`; `allocate_next_token()` keeps
   replacing the counter with `rename(2)` under `LOCK_EX` (section 3.4). Open
   proceeds in steps 1–6 (closing `external_root_fd_` and `lock_fd_`, if opened,
   before returning on any error):
   1. If `<lineage_root>/.meta/token_seq` exists: the lineage exists. Validate
      `<lineage_root>/.meta/token_seq` (opened with
      `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` and verified
      `S_ISREG(st.st_mode)` via `fstat`: size `20` bytes,
      `magic == "H5OSSEQ1"`, and valid CRC-32C; else return `errc_t::corrupt`,
      and return `errc_t::io_error` if `.meta/token_seq` is a symlink or
      non-regular file or an OS open/stat/read error occurs — the token counter
      is **never** re-initialized) and verify the layout:
      - Check every layout directory entry (`<lineage_root>`, `.meta`,
        `.meta/tokens`, `packs`, `nodes`, `commits`, `refs`, `.tmp`) without
        following symlinks (`lstat` or `open` with
        `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` + `fstat`):
        - If `.meta` or `.meta/tokens` (or any other required layout directory)
          is absent (`ENOENT`), return `errc_t::corrupt`.
        - If any existing layout entry is a symlink (`S_ISLNK` / `ELOOP` /
          `ENOTDIR`), is not a directory (`!S_ISDIR`), or resides on a different
          filesystem device (`st_dev`) from `<lineage_root>`, return
          `errc_t::io_error`.
      - If `.lock` was not already opened in step 3: open
        `<lineage_root>/.lock` with `O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC`
        (mode `0644`) and verify via `fstat` that it is a regular file
        (`S_ISREG(st.st_mode)`) with the same `st_dev` as `<lineage_root>`; a
        symlink, a non-regular file, or a different `st_dev` returns
        `errc_t::io_error`. `<lineage_root>/.lock` is never unlinked or
        replaced, guaranteeing that all processes lock the same inode.
      - Call `make_lineage_durable()` immediately before `open` returns
        success. `make_lineage_durable()` calls
        `fsync_dir(<lineage_root>/.meta)`, then `fsync_dir(<lineage_root>)`,
        then `fsync_dir` on the parent directory of `<lineage_root>`; any
        failure returns `errc_t::io_error` (`ENOENT` on a layout directory
        returns `errc_t::corrupt`). Every successful path runs it: an existing
        lineage, the creator after a successful `link` (step 5), and the
        opener that loses `link` with `EEXIST` (step 5), because both creation
        outcomes go to step 1.
   2. If `<lineage_root>/.meta/token_seq` is absent (`ENOENT`) and
      `cfg.create_if_missing` is `false`: probe for data entries (probing
      `refs/`, `.meta/tokens/`, `packs/`, `nodes/`, and `commits/` without
      following symlinks, treating `ENOENT` on `<lineage_root>` or a missing
      subdirectory as having no entries there and returning `errc_t::io_error`
      on any symlink/non-directory or OS directory read error). If no data
      entries exist, return `errc_t::not_found`. If data entries exist, check
      `<lineage_root>/.meta/token_seq` again before returning `corrupt`: if it
      now exists, another opener created the lineage meanwhile, so go to
      step 1; if it is still absent, return `errc_t::corrupt`. Create nothing.
      Test-only hook (compiled only with `OBJSTORE_ENABLE_TEST_HOOKS` ON): the
      backend calls hook point `after_data_probe` (API declared in
      `objstore/include/objstore/test_hooks.hpp`, section 6.1) after data
      entries are found and before the re-check.
   3. If `<lineage_root>/.meta/token_seq` is absent (`ENOENT`) and
      `cfg.create_if_missing` is `true`:
      - `mkdir` `<lineage_root>` (mode `0755`), tolerating `EEXIST`; any other
        `mkdir` failure, such as an absent parent directory of
        `<lineage_root>`, returns `errc_t::io_error`.
      - Test-only hook (compiled only with `OBJSTORE_ENABLE_TEST_HOOKS` ON):
        the backend calls hook point `after_lineage_mkdir` (API declared in
        `objstore/include/objstore/test_hooks.hpp`, section 6.1) after the
        `mkdir` of `<lineage_root>` and before the containment recheck.
      - **Containment recheck:** open `<lineage_root>` with
        `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` (a symlink, a
        non-directory, or an `open`/`fstat` failure returns
        `errc_t::io_error`) and repeat both ancestry walks of item 1 above
        ("Validate required, disjoint roots") against `external_root_fd_`,
        using this descriptor's `(st_dev, st_ino)`: the external root must not
        equal or be an ancestor of the lineage root, and the lineage root must
        not equal or be an ancestor of the external root. An overlap returns
        `errc_t::invalid_argument`. Retain this descriptor for the rest of
        `open` and close it before `open` returns on every path.
      - Relative to the retained descriptor, `mkdirat` the layout directories
        `packs`, `nodes`, `commits`, `refs`, `.tmp`, `.meta`, and
        `.meta/tokens` (mode `0755`), each tolerating `EEXIST`, and verify each
        with `openat` (`O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC`) +
        `fstat` as a real directory on the same `st_dev` as `<lineage_root>`;
        an existing entry that is not a real directory, a cross-device entry,
        or any other `mkdirat` failure returns `errc_t::io_error`. A later
        swap of the `<lineage_root>` path cannot redirect these operations.
      - Relative to the retained descriptor (with `openat`): open
        `<lineage_root>/.lock` with `O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC`
        (mode `0644`) and verify via `fstat` that it is a regular file
        (`S_ISREG(st.st_mode)`) with the same `st_dev` as `<lineage_root>`; a
        symlink, a non-regular file, or a different `st_dev` returns
        `errc_t::io_error`.

      These steps are idempotent and safe for concurrent openers; none of them
      makes the lineage exist. From here until `open` returns, every operation
      on the lineage (step 4's probes, step 5's staging and `link`, and the
      return through step 1, including its layout checks, the `.lock` open
      and `make_lineage_durable()`) resolves relative to the retained
      `<lineage_root>` descriptor (`openat`, `fstatat` with
      `AT_SYMLINK_NOFOLLOW`, `linkat`, `unlinkat`; `fsync_dir` on the retained
      descriptor itself for `<lineage_root>`), so a swap of the
      `<lineage_root>` path after the containment recheck cannot redirect
      them. `make_lineage_durable()` opens the parent via `openat(lineage_fd,
      "..", ...)`. An existing lineage reached directly in step 1 likewise
      uses the descriptor validated by the ancestry checks.
   4. **Data check:** If data entries exist, check
      `<lineage_root>/.meta/token_seq` again. If it now exists, another opener
      created the lineage meanwhile: go to step 1. If it is still absent: return
      `errc_t::corrupt` (data without a counter; the counter is never
      re-initialized). Data can only be written through an open store, and an
      open store implies an installed counter, so the re-check removes a false
      `corrupt`. Test-only hook (compiled only with `OBJSTORE_ENABLE_TEST_HOOKS`
      ON): the backend calls hook point `after_data_probe` (API declared in
      `objstore/include/objstore/test_hooks.hpp`, section 6.1) after data
      entries are found and before the re-check.
   5. Stage a 20-byte `"H5OSSEQ1"` record with `last_seq = 0` (and CRC-32C) in
      `.tmp/` via `stage_temp_file` (`write` + `fsync` + `close`), then
      `linkat(lineage_fd, staged, lineage_fd, ".meta/token_seq", 0)` (relative to
      the descriptor retained in step 3). Test-only hook
      (compiled only with `OBJSTORE_ENABLE_TEST_HOOKS` ON): the backend calls
      hook point `before_initial_link` (API declared in
      `objstore/include/objstore/test_hooks.hpp`, section 6.1) after staging
      and before `link`.
      - `link` succeeds (`0`): this process created the lineage. Unlink the
        staged file, then go to step 1, which validates the counter, verifies
        the layout, and calls `make_lineage_durable()` before returning. This
        path has no `fsync_dir` calls of its own (M1 design choice: one code
        path, step 1, makes every successful open durable).
      - `link` fails with `EEXIST`: another opener won. Unlink the staged file,
        then go to step 1. Test-only (hooks ON): before going to step 1, the
        backend increments the `initial_link_eexist` counter (section 6.1).
      - Any other `link` `errno`: unlink the staged file and return
        `errc_t::io_error`.
   6. **Durability argument:** A store is returned only after
      `make_lineage_durable()` (step 1) has made the counter's directory entry
      and the lineage directory entry durable, so any object or ref written
      through any open store is written after the counter is durable. A crash
      before the `link` leaves no counter and no data; unless another opener
      installs the counter meanwhile, the next creating `open` retries from
      step 3, and a non-creating `open` returns `not_found` in step 2. A crash
      after the `link` but before any opener completes
      `make_lineage_durable()` can lose the counter, but no store had been
      returned yet by any process, so no data exists.

### 3.2 `fsync`, atomic staging, and `errno` mapping discipline

To ensure correctness across process exit, crashes, and concurrent readers
without ever exposing partially written or non-durable objects:

1. **Saving `errno` before cleanup and `EINTR` discipline:** Immediately after
   any failing POSIX call, capture `const int saved_errno = errno;` before
   invoking cleanup calls such as `close(2)`, `unlink(2)`, or
   `flock(..., LOCK_UN)`, so cleanup syscalls cannot overwrite the originating
   `errno`. Retry `EINTR` in loops only on `read`, `pread`, `write`, and `flock`
   before classifying failure. Syscalls outside those retry loops (`open`,
   `openat`, `fstat`, `lstat`, `mkdir`, `fsync`, `link`, `rename`, `unlink`,
   `opendir`, `readdir`, and `close(2)`, which must never be retried after
   `EINTR` on POSIX/Linux because the file descriptor is already closed) are not
   retried on `EINTR`; if one fails with `EINTR`, `saved_errno == EINTR` is
   mapped directly by the `errno` table below (`errc_t::io_error` everywhere
   outside the `put_ref` commit and post-commit paths,
   `{cas_outcome_t::failed_pre_cas, errc_t::io_error}` before the `put_ref`
   commit point, and `{cas_outcome_t::unknown, errc_t::uncertain}` on ambiguous
   `put_ref` `link`/`rename` or post-commit persistence).
2. **Staging helper (`stage_temp_file`):** Generate a unique path
   `<lineage_root>/.tmp/tmp.<pid>.<atomic_counter>`, open with
   `O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC` (mode `0644`, masked
   by `umask`; retry with the next counter on `EEXIST`), write all bytes in a
   loop handling `EINTR` and short `write(2)` calls, call `fsync(fd)`, and check
   `close(fd) == 0`. On any error, capture `saved_errno`, close `fd` if still
   open, attempt to unlink the temporary path if created, and map `saved_errno`
   per the table below (`ENOENT` on opening inside `.tmp/` after `local_store_t::open`
   indicates a missing layout directory and maps to `errc_t::corrupt` —
   `{cas_outcome_t::failed_pre_cas, errc_t::corrupt}` before the `put_ref`
   commit point and `{cas_outcome_t::unknown, errc_t::uncertain}` after it —
   while any other error maps to `errc_t::io_error`). All subdirectories under
   `<lineage_root>` must reside on the same local POSIX filesystem (verified on
   `open`); if a subsequent `link(2)` or `rename(2)` nevertheless fails with
   `EXDEV` (for example, due to a mount added after `open`), it is handled
   deterministically per the `errno` mapping table below (`errc_t::io_error` for
   `put_immutable` and metadata updates;
   `{cas_outcome_t::failed_pre_cas, errc_t::io_error}` for `put_ref` `rename`;
   `{cas_outcome_t::unknown, errc_t::uncertain}` for `put_ref` `link`).

   Cleanup attempts to unlink only the call's own staging name, once and
   without retry on `EINTR`; successful `rename` consumes that name. An unlink
   failure can leave the name behind. It does not override a primary error or
   a lost or ambiguous CAS. After the initial counter link succeeds (or gets
   `EEXIST`), or an immutable link succeeds (or finds identical bytes), report
   any unlink failure as `io_error` after validation and durability checks
   succeed. After a successful ref link, report it as `{unknown, uncertain}`
   even if the ref and binding are durable.
3. **Directory sync helper (`fsync_dir`):** Open the target directory with
   `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC`. For the parent sync in
   `make_lineage_durable()`, open `..` relative to the lineage descriptor with
   `O_RDONLY | O_DIRECTORY | O_CLOEXEC`. Invoke `fsync(dir_fd)` and check
   `close(dir_fd) == 0` (capturing `saved_errno` before closing on `fsync`
   failure). Call `fsync_dir` after every directory-mutating `mkdir`, `link(2)`,
   or `rename(2)`, on idempotent `put_immutable` hits, on the per-call read
   sync barrier (section 3.3), and on ref recovery
   barriers (section 3.4). After `local_store_t::open`, if opening a required
   layout directory in `fsync_dir` fails with `ENOENT`, `fsync_dir` returns
   `errc_t::corrupt` (`{cas_outcome_t::failed_pre_cas, errc_t::corrupt, "", ...}`
   before the `put_ref` commit point); any other `open` `errno` or any `fsync`
   or unretried `close(2)` failure (including `EINTR`) returns
   `errc_t::io_error` (`{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`
   before the `put_ref` commit point) — except after the `put_ref` commit point
   (`link == 0` or `rename == 0` on `refs/<branch>`), where `refs/<branch>` is
   already visible in the filesystem namespace and any `fsync_dir` failure
   (including `ENOENT`) must return
   `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}` (section 3.4).
   With `OBJSTORE_ENABLE_TEST_HOOKS` ON, every `fsync_dir` call increments a
   per-target counter and can be made to fail once with `EIO` (mapped to
   `errc_t::io_error`) through `objstore/include/objstore/test_hooks.hpp`
   (section 6.1).
4. **Authoritative `errno`-to-`errc_t` mapping:** All `local_store_t` operations
   classify captured `saved_errno` values according to one table:

   | Syscall site / operation | `saved_errno` / condition | Mapped result |
   | --- | --- | --- |
   | `open` probing `.meta/token_seq` with `create_if_missing == false` | `ENOENT` (and no data entries exist) | `errc_t::not_found` (`errc_t::corrupt` if data entries exist without `.meta/token_seq`) |
   | Existing-lineage `open` or any post-`open` operation encountering a missing `.meta/token_seq` or any missing required layout directory (`<lineage_root>`, `packs`, `nodes`, `commits`, `refs`, `.tmp`, `.meta`, `.meta/tokens`) — including layout verification, `stage_temp_file`, pre-commit `fsync_dir`, `put_immutable` `link` when `<kind_dir>` is absent, `read_token_seq` / `allocate_next_token` `rename`, `ref_recovery_barrier`, pre-commit token repair `rename`, and immutable read/stat `<kind_dir>` open | `ENOENT` | `errc_t::corrupt` (`{cas_outcome_t::failed_pre_cas, errc_t::corrupt}` before the `put_ref` commit point) |
   | Read/stat `open` or `openat` of `<id>` inside an existing `<kind_dir>`, `refs/<branch>` inside an existing `refs/`, `.meta/tokens/<branch>` inside an existing `.meta/tokens/`, or `ext.key` components under `external_root_fd_` | `ENOENT` | `errc_t::not_found` (`If-Match` missing ref maps to `{lost, precondition_failed}`; missing `.meta/tokens/<branch>` triggers token repair under `LOCK_EX`) |
   | Any `open` / `openat` / `lstat` / `fstat` encountering a symlink (except `external_root` itself at `open`), non-directory traversal component, non-regular target file, negative `st_size`, or mismatched `st_dev` | `ELOOP`, `ENOTDIR` (including intermediate symlinks opened with `O_DIRECTORY \| O_NOFOLLOW` on Linux), `!S_ISDIR`, `!S_ISREG`, `st_size < 0`, or cross-device layout subdir | `errc_t::io_error` (`{failed_pre_cas, io_error}` in `put_ref`) |
   | `stage_temp_file` `open` (`O_CREAT \| O_EXCL`) | `EEXIST` | Retry with next atomic temp counter |
   | `open` (new-lineage step 5) `link(staged, ".meta/token_seq")` | `EEXIST` | Unlink staged file and validate existing lineage from `open` step 1 (any other `errno`, including `EINTR`, -> `errc_t::io_error`) |
   | `put_immutable` `link(tmp, target)` | `EEXIST` | Compare existing file bytes: `ok` (`created = false`) after `fsync(fd)` + `fsync_dir` if identical; `errc_t::conflict` if length or bytes differ |
   | `put_immutable` `link(tmp, target)` | `ENOENT` when `<lineage_root>/<kind_dir>` or `<lineage_root>/.tmp` is absent (checked after the failure) -> `errc_t::corrupt`; any other `errno != EEXIST` (including `EXDEV`, `ENOSPC`, `EROFS`, `EACCES`, `EIO`, `EINTR`) -> `errc_t::io_error` | `errc_t::corrupt` or `errc_t::io_error` |
   | `put_ref` (`If-None-Match: *`) `link(tmp_body, "refs/<branch>")` | `EEXIST` | `{cas_outcome_t::lost, errc_t::precondition_failed}` |
   | `put_ref` (`If-None-Match: *`) `link(tmp_body, "refs/<branch>")` | Any `errno != EEXIST` (including `EINTR`) | `{cas_outcome_t::unknown, errc_t::uncertain}` |
   | `put_ref` (`If-Match`) `rename(tmp_body, "refs/<branch>")` | `EACCES`, `EPERM`, `ENOENT`, `ENOTDIR`, `EINVAL`, `EROFS`, `EXDEV`, `ENAMETOOLONG`, `ENOSPC`, `EDQUOT`, `EBUSY` | `{cas_outcome_t::failed_pre_cas, errc_t::io_error}` (proves `refs/<branch>` was not replaced) |
   | `put_ref` (`If-Match`) `rename(tmp_body, "refs/<branch>")` | Any other `errno` (e.g., `EIO`, `ENOMEM`, `EINTR`) | `{cas_outcome_t::unknown, errc_t::uncertain}` (ambiguous commit outcome) |
   | Post-commit ref persistence (`fsync_dir("refs")`, `.meta/tokens/<branch>` stage/`rename`, `fsync_dir(".meta/tokens")`) after `link == 0` or `rename == 0` on `refs/<branch>` | Any `errno` (including `ENOENT` and `EINTR`) | `{cas_outcome_t::unknown, errc_t::uncertain}` |
   | All other OS / filesystem calls (`read`, `pread`, `write`, and `flock` after `EINTR` retry loops; `open`, `openat`, `fstat`, `lstat`, `mkdir`, `fsync`, non-`ENOENT` `fsync_dir`, unretried `close`, `opendir`, `readdir`, non-`ENOENT` `.meta/token_seq` `rename`, and non-`ENOENT` pre-commit token repair `rename`) | Any remaining `errno` (including `EINTR` on syscalls outside retry loops) | `errc_t::io_error` (`{failed_pre_cas, io_error}` before `put_ref` commit point) |

### 3.3 `put_immutable` and native immutable read operations

#### `put_immutable(kind, id, data)`

1. Validate `validate_object_id(id)` (must be `[0-9a-f]{64}`, returning
   `errc_t::invalid_argument` on failure). Note: `put_immutable` at the store
   layer accepts any valid 64-hex key and computes `digest = sha256(data)` into
   `put_receipt_t::sha256` (propagating `errc_t::io_error` if OpenSSL fails);
   the typed `store_io` writers derive `id = format_hex64(*sha256(data))` (or
   `*sha256_hex(data)`) and verify the returned receipt
   (`sections/publication.tex:130-135`).
2. Stage `data` into `<lineage_root>/.tmp/tmp.<pid>.<seq>` via `stage_temp_file`
   (`write` + `fsync` + `close`).
3. Attempt exclusive atomic creation via `link(tmp_path, target_path)`, capture
   `saved_errno = errno` if `link != 0`, and unconditionally `unlink(tmp_path)`:
   - **Key did not exist (`link` returns 0):** Call `fsync_dir` on
     `<lineage_root>/<kind_dir>` (propagating `errc_t::corrupt` or
     `errc_t::io_error` per section 3.2 on failure), and return
     `put_receipt_t{ .key = "<kind_dir>/<id>", .version = "", .size = data.size(), .sha256 = *digest, .created = true }`.
   - **Key already exists (`link` fails with `saved_errno == EEXIST`):** Open
     the existing `target_path` with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` (mapping errors per
     section 3.2), `fstat` it (verifying `S_ISREG(st.st_mode)` and
     `st.st_size >= 0`; otherwise close `fd` and return `errc_t::io_error`), and
     compare length and contents byte-for-byte against `data` in bounded chunks
     (`sections/publication.tex:128`):
     - **Identical bytes:** To uphold durable-before-visible even if a prior
       writer crashed after `link` and before `fsync_dir`, call `fsync(fd)` on
       the existing file, close `fd` (checking error), and call `fsync_dir` on
       `<lineage_root>/<kind_dir>` (returning `errc_t::io_error` — or
       `errc_t::corrupt` if `<kind_dir>` is absent per section 3.2 — if either
       sync fails) before returning idempotent success with `created = false`,
       `size = data.size()`, and `sha256 = *digest`.
     - **Different bytes (or different length, including early EOF on read):**
       Close `fd`, leave the existing file untouched, and return
       `errc_t::conflict`.
   - **Any other `link` failure (`saved_errno != EEXIST`):** Return
     `errc_t::corrupt` if `saved_errno == ENOENT` and
     `<lineage_root>/<kind_dir>` is absent after `open` (section 3.2), otherwise
     `errc_t::io_error`.

#### `stat_immutable`, `get_immutable`, and `get_immutable_range`

All native immutable read and metadata calls resolve `<target_path>` =
`<lineage_root>/<kind_dir>/<id>` without taking `flock`. Each call opens
`<lineage_root>/<kind_dir>` with `O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
O_CLOEXEC` (`ENOENT` -> `errc_t::corrupt`; any other `errno`, including `ELOOP`,
`ENOTDIR`, or `EINTR` -> `errc_t::io_error`) and opens `<id>` relative to that
directory descriptor via
`openat(kind_dfd, id, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)` (closing
`kind_dfd` afterward; `ENOENT` on `<id>` -> `errc_t::not_found`, and any other
`errno`, including `ELOOP` or `EINTR` -> `errc_t::io_error`), so a missing
`<lineage_root>/<kind_dir>` after `open` always maps to `errc_t::corrupt` rather
than `errc_t::not_found`.

Before any successful `stat_immutable`, `get_immutable`, or
`get_immutable_range` returns, the backend calls `fsync_dir` on
`<lineage_root>/<kind_dir>` unconditionally: one directory sync per successful
call, after the call's checks and before it returns success, with no flag and
no caching. Another process may `link` an object into `<kind_dir>` at any time,
and an earlier sync cannot cover a later `link`. The cost is one directory
`fsync` per immutable read call; batching is a later optimization and must not
weaken this rule. A failed sync returns `errc_t::io_error` (or `errc_t::corrupt`
if opening `<kind_dir>` in `fsync_dir` fails with `ENOENT` per section 3.2), and
the call's output is unchanged.

1. **`stat_immutable(kind, id)`:**
   - Validate `validate_object_id(id)` (`errc_t::invalid_argument`).
   - Open `<target_path>` under verified `<lineage_root>/<kind_dir>` with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` (`ENOENT` on `<kind_dir>`
     -> `errc_t::corrupt`; `ENOENT` on `<id>` -> `errc_t::not_found`; any other
     `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)` and close `fd`: if `fstat != 0`,
     `!S_ISREG(st.st_mode)`, or `st.st_size < 0`, return `errc_t::io_error`.
   - Call `fsync_dir` on `<lineage_root>/<kind_dir>` unconditionally (returning
     `errc_t::io_error` on sync failure, or `errc_t::corrupt` if `<kind_dir>` is
     missing, and no `object_meta_t`).
   - Return `object_meta_t{ .size = static_cast<std::uint64_t>(st.st_size), .version = "" }`.
2. **`get_immutable(kind, id, max_size)`:**
   - Validate `validate_object_id(id)` (`errc_t::invalid_argument`).
   - Open `<target_path>` under verified `<lineage_root>/<kind_dir>` with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` (`ENOENT` on `<kind_dir>`
     -> `errc_t::corrupt`; `ENOENT` on `<id>` -> `errc_t::not_found`; any other
     `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)`: if `fstat != 0`, `!S_ISREG(st.st_mode)`, or
     `st.st_size < 0`, close `fd` and return `errc_t::io_error`. Let
     `file_size = static_cast<std::uint64_t>(st.st_size)`.
   - **Size ceiling check before allocation:** Compute the effective limit
     `effective_max = std::min(max_size, class_max(kind))`, where
     `class_max(kind)` is the M1 class maximum from section 2.3 (`301,989,952` B
     for `pack`, `12,320` B for `node`, `9,659` B for `commit`). If
     `file_size > effective_max`, close `fd` and return `errc_t::corrupt`
     without allocating a buffer or reading the file (section 2.3). If
     `file_size > std::numeric_limits<std::size_t>::max()`, close `fd` and
     return `errc_t::io_error`.
   - Allocate `std::vector<std::byte> buf(static_cast<std::size_t>(file_size))`
     and read `file_size` bytes via a `pread(2)` loop advancing `done` from `0`
     and retrying on `EINTR`:
     - If `pread` returns `0` before `done == file_size` (concurrent truncation
       after `fstat`), close `fd` and return `errc_t::short_object`.
     - If `pread` returns `< 0` (non-`EINTR`), capture `saved_errno`, close
       `fd`, and return `errc_t::io_error`.
   - Close `fd`. Call `fsync_dir` on `<lineage_root>/<kind_dir>`
     unconditionally (on sync failure, discard `buf` and return
     `errc_t::io_error`, or `errc_t::corrupt` if `<kind_dir>` is missing).
     Return `buf`.
3. **`get_immutable_range(kind, id, offset, out)`:**
   - Validate `validate_object_id(id)` (`errc_t::invalid_argument`).
   - Check arithmetic bounds: if `out.size() > UINT64_MAX - offset` or
     `offset + out.size() > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())`,
     return `errc_t::invalid_argument`.
   - Open `<target_path>` under verified `<lineage_root>/<kind_dir>` with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` (`ENOENT` on `<kind_dir>`
     -> `errc_t::corrupt`; `ENOENT` on `<id>` -> `errc_t::not_found`; any other
     `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)`: if `fstat != 0`, `!S_ISREG(st.st_mode)`, or
     `st.st_size < 0`, close `fd` and return `errc_t::io_error`. Let
     `file_size = static_cast<std::uint64_t>(st.st_size)`.
   - Enforce exact range bounds (`not_found` checked before `short_object`): if
     `offset > file_size` or `out.size() > file_size - offset`, close `fd` and
     return `errc_t::short_object`. (When `out.empty()` and
     `offset <= file_size`, close `fd`, run the `fsync_dir` step below, and
     return `result_t<void>{}`.)
   - Call `fsync_dir` on `<lineage_root>/<kind_dir>` unconditionally, before
     any byte is written to `out` (on sync failure, close `fd` and return
     `errc_t::io_error`, or `errc_t::corrupt` if `<kind_dir>` is missing, with
     `out` unchanged).
   - Read `out.size()` bytes via a `pread(2)` loop advancing `offset + done` and
     retrying on `EINTR`:
     - If `pread` returns `0` before `done == out.size()` (concurrent truncation
       after `fstat`), close `fd` and return `errc_t::short_object`.
     - If `pread` returns `< 0` (non-`EINTR`), capture `saved_errno`, close
       `fd`, and return `errc_t::io_error`.
   - Close `fd` and return `result_t<void>{}`.
### 3.4 Stored conditional tokens and lock protocol for refs

*(M1 design choice satisfying `poc/CHARTER.md:72,138-141` and
`sections/publication.tex:23-27,37-39,172-175`.)*

`<lineage_root>/refs/<branch>` stores the raw serialized ref payload bytes `H`
and nothing else, identical to the object body stored on S3 or an emulator. The
conditional version token `E` is **not** computed from the ref bytes and **not**
taken from generation `g`; it is a **stored monotonic token** minted from
`<lineage_root>/.meta/token_seq` and bound in
`<lineage_root>/.meta/tokens/<branch>`.

#### Private `.meta` record layouts (little-endian)

- **`<lineage_root>/.meta/token_seq` (20 bytes):**

  | Offset | Width | Type | Field | Constraints |
  | --- | --- | --- | --- | --- |
  | `0` | `8` | `char[8]` | `magic` | ASCII `"H5OSSEQ1"` (`48 35 4f 53 53 45 51 31`) |
  | `8` | `8` | `uint64_t` | `last_seq` | `0` installed at lineage creation by no-replace `link(2)`; highest issued sequence number (`>= 1`) thereafter |
  | `16` | `4` | `uint32_t` | `crc32c` | CRC-32C of bytes `0..15` |

  Token `seq` (`uint64_t`, `seq >= 1`) formats as the 17-character ASCII string
  `"v"` + 16 lowercase hex digits, e.g., `"v0000000000000001"`. Sequence `0`
  (`last_seq = 0`) is the initial counter value installed at lineage creation by
  a no-replace `link(2)` (section 3.1) — not by `rename(2)` — and is never
  issued as a ref token. Only that first install uses `link(2)`; subsequent
  counter updates in `allocate_next_token()` replace `.meta/token_seq` via
  `rename(2)` under `LOCK_EX`.

- **`<lineage_root>/.meta/tokens/<branch>` (60 bytes):**

  | Offset | Width | Type | Field | Constraints |
  | --- | --- | --- | --- | --- |
  | `0` | `8` | `char[8]` | `magic` | ASCII `"H5OSTOK1"` (`48 35 4f 53 54 4f 4b 31`) |
  | `8` | `8` | `uint64_t` | `token_seq` | Assigned sequence (`1 <= token_seq <= last_seq`) |
  | `16` | `8` | `uint64_t` | `ref_inode` | `uint64_t(st.st_ino)` of `refs/<branch>` |
  | `24` | `32` | `uint8_t[32]` | `body_sha256` | SHA-256 of the `refs/<branch>` body bytes |
  | `56` | `4` | `uint32_t` | `crc32c` | CRC-32C of bytes `0..55` |

#### Synchronization protocol

`local_store_t` enforces a single-process-per-instance rule (section 3.1): a
`local_store_t` and its `O_CLOEXEC` `lock_fd_` must never be used after
`fork(2)` in either parent or child, and each process opens its own
`local_store_t`. Every ref operation (`get_ref` and `put_ref`) serializes across
threads in the instance with `std::mutex ref_mu_` and across processes with
exclusive `flock(lock_fd_, LOCK_EX)` (retrying `flock` on `EINTR`); there is
**no `LOCK_SH` fast path**. Before the recovery barrier, compare the named
`.lock` under the reopened root (without following symlinks) with the held
lock descriptor by `(st_dev, st_ino)`. A missing or replaced `.lock` is
`io_error` (`failed_pre_cas` for `put_ref`).

`LOCK_UN` retries on `EINTR`. On any other failure, the backend closes and
invalidates the lock descriptor while still holding `ref_mu_`; later ref calls
cannot acquire it on this instance. An unlock failure changes a successful
`get_ref` to `io_error` and preserves an existing read error. For `put_ref`,
it changes `ok` to `{unknown, uncertain}` and `lost` to
`{failed_pre_cas, io_error}`, without returning a token. It preserves an
existing `unknown` or `failed_pre_cas`.

The steps below assume successful cleanup and unlock unless noted otherwise:

1. **`read_token_seq()` and `allocate_next_token()` (caller holds `ref_mu_` + `LOCK_EX`):**
   - Verify `<lineage_root>/.meta` exists as a real directory (`ENOENT` ->
     `errc_t::corrupt`; `ELOOP`, `ENOTDIR`, `!S_ISDIR`, or any other `errno` ->
     `errc_t::io_error`) and open `<lineage_root>/.meta/token_seq` with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`. If `.meta/token_seq` is
     absent (`ENOENT`), return `errc_t::corrupt` — the counter is never
     re-initialized. If `open` fails with any other `errno` (including `ELOOP`
     or `EINTR`), if `fstat` fails, `!S_ISREG(st.st_mode)`, or `st.st_size < 0`,
     or if `pread` fails (retrying on `EINTR`; any non-`EINTR` `errno` ->
     `errc_t::io_error`), return `errc_t::io_error`.
   - Read and validate the 20-byte `"H5OSSEQ1"` record: if byte length `!= 20`
     (from `fstat` or early EOF on `pread`), `magic != "H5OSSEQ1"`, or `crc32c`
     mismatches, return `errc_t::corrupt`. `read_token_seq()` returns
     `last_seq`.
   - `allocate_next_token()` reads `prev = read_token_seq()`, fails with
     `errc_t::io_error` if `prev == UINT64_MAX`, sets `next = prev + 1`
     (`next >= 1`), stages the 20-byte `"H5OSSEQ1"` record (`last_seq = next`)
     into `.tmp/` via `stage_temp_file` (a staging failure maps per section 3.2:
     `ENOENT` on a missing `.tmp/` -> `errc_t::corrupt`, any other error ->
     `errc_t::io_error`), `rename`s it over `.meta/token_seq`
     under `ref_mu_` + `LOCK_EX` (only the initial `last_seq = 0` install at
     lineage creation uses `link(2)`; on `rename` failure, `unlink` the staged
     file and map `ENOENT` when `.meta/` or `.tmp/` is absent to `errc_t::corrupt` and any
     other `errno` to `errc_t::io_error`), calls `fsync_dir(".meta")` (`ENOENT`
     on opening `.meta` -> `errc_t::corrupt`; any other `errno`, including
     `EINTR` on unretried `close(2)`, -> `errc_t::io_error`), and returns
     `next`.
2. **Recovery barrier and token resolution helper (`ref_recovery_barrier` and `read_or_repair_tok`, caller holds `ref_mu_` + `LOCK_EX`):**
   - **`ref_recovery_barrier(branch)`:**
     1. Check that `<lineage_root>/refs`, `<lineage_root>/.meta`, and
        `<lineage_root>/.meta/tokens` exist as real directories (`ENOENT` ->
        `errc_t::corrupt`; `ELOOP`, `ENOTDIR`, `!S_ISDIR`, or any other `errno`
        -> `errc_t::io_error`) and call `last_seq = read_token_seq()`
        (propagating `errc_t::corrupt` or `errc_t::io_error`), so an absent
        `refs/`, `.meta/`, `.meta/tokens/`, or `.meta/token_seq` after `open`
        fails with `errc_t::corrupt` on every ref operation.
     2. Open `<lineage_root>/refs/<branch>` with
        `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`:
        - If opened: call `fstat(fd, &st)` (`fstat != 0`,
          `!S_ISREG(st.st_mode)`, or `st.st_size < 0` -> close `fd` and return
          `errc_t::io_error`), enforce the 80-byte ref class ceiling
          (section 2.3) by closing `fd` and returning `errc_t::corrupt` if
          `static_cast<std::uint64_t>(st.st_size) > 80`, and call `fsync(fd)` on
          the ref file (on failure with any `errno`, capture `saved_errno`,
          close `fd`, and return `errc_t::io_error`).
        - If `open` fails with `ENOENT`: record that `refs/<branch>` is absent
          and continue the barrier (step 3 still opens and syncs `refs/`, so a
          concurrently removed `refs/` directory still fails with
          `errc_t::corrupt`).
        - Any other `open` failure (including `ELOOP`, `ENOTDIR`, `EISDIR`,
          `EACCES`, `EIO`, or `EINTR`): return `errc_t::io_error`.
     3. Call `fsync_dir("refs")` and `fsync_dir(".meta/tokens")`. If opening
        `refs` or `.meta/tokens` fails with `ENOENT`, close `fd` (if open) and
        return `errc_t::corrupt` (`get_ref` returns `errc_t::corrupt`; `put_ref`
        returns `{cas_outcome_t::failed_pre_cas, errc_t::corrupt, "", ...}`). If
        either directory sync fails with any other `errno` (including `ELOOP`,
        `ENOTDIR`, `EIO`, or `EINTR` on `fsync` or unretried `close(2)`), close
        `fd` (if open) and return `errc_t::io_error` (`get_ref` returns
        `errc_t::io_error`; `put_ref` returns
        `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`).
   - **`read_or_repair_tok(branch, fd, st, last_seq)`** (invoked when the
     barrier found `refs/<branch>` present, with `st.st_size <= 80` already
     verified by `ref_recovery_barrier`):
     1. Read all `st.st_size` bytes from `fd` into `body` (`pread` loop retrying
        on `EINTR`; early EOF -> `errc_t::short_object`; any non-`EINTR` OS
        error -> `errc_t::io_error`), close `fd`, and compute
        `digest = sha256(body)` (propagating `errc_t::io_error` if OpenSSL
        fails).
     2. Open `<lineage_root>/.meta/tokens/<branch>` with
        `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`:
        - **Present:** `fstat` (`fstat != 0`, `!S_ISREG(tok_st.st_mode)`, or
          `tok_st.st_size < 0` -> `errc_t::io_error`), read (`pread` loop
          retrying on `EINTR`; any non-`EINTR` OS error -> `errc_t::io_error`),
          and validate the 60-byte `"H5OSTOK1"` record:
          - If `tok_st.st_size != 60` (or early EOF `< 60` bytes),
            `magic != "H5OSTOK1"`, `crc32c` mismatches, `rec.token_seq == 0`, or
            `rec.token_seq > last_seq`, return `errc_t::corrupt`. A
            **malformed** token record cannot arise from an interrupted atomic
            `stage_temp_file` + `rename` and is never repaired.
          - If `rec.ref_inode == uint64_t(st.st_ino)`: when
            `rec.body_sha256 == *digest`, the binding already matches the
            current ref (including after an interrupted install whose
            binding is observed after recovery, because the crash or
            `fsync_dir(".meta/tokens")` error came after the token record was
            installed, and `ref_recovery_barrier` has now synced `refs/<branch>`, `refs/`, and
            `.meta/tokens/`); accept the binding as is and return
            `(body, format_token(rec.token_seq))` without allocating a new
            sequence. If `rec.body_sha256 != *digest`, return `errc_t::corrupt`
            before decoding. For example, if an in-place truncation is already
            reflected in `st.st_size`, the same-inode binding still has the
            old digest. By contrast, a successful raw `put_ref` of `1..79`
            bytes records a matching binding: `get_ref` can return those bytes,
            and calling `decode_ref` directly on them returns
            `errc_t::short_object`.
          - If `rec.ref_inode != uint64_t(st.st_ino)`: the record is a
            structurally valid **stale** binding from a previous ref inode (for
            example, when a prior `If-Match` writer crashed or errored after
            atomically `rename`-replacing `refs/<branch>`, so that the binding
            observed after recovery is the previous ref's). Proceed to step 3
            to repair.
        - **Missing (`ENOENT`):** Possible when a prior `If-None-Match: *`
          writer crashed or errored after linking `refs/<branch>`, so that no
          binding is observed after recovery (unless
          `.meta/tokens/` itself was removed after the barrier, which step 3
          detects as `ENOENT` -> `errc_t::corrupt`). Proceed to step 3 to
          repair.
        - **Any other `open` error (e.g., `ELOOP`, `ENOTDIR`, `EISDIR`,
          `EACCES`, `EIO`, `EINTR`):** Return `errc_t::io_error`.
     3. **Repair missing or valid-stale binding (never invoked for an
        already-matching binding):** Executed only by `get_ref(branch)` or
        `put_ref(branch, body, if_match_t)` while holding `ref_mu_` and
        `flock(lock_fd_, LOCK_EX)` when `.meta/tokens/<branch>` is missing or
        valid-stale. Mint `seq = allocate_next_token()`, stage the 60-byte
        `"H5OSTOK1"` record with `(seq, uint64_t(st.st_ino), *digest)` via
        `stage_temp_file` in `.tmp/` (a staging failure maps per section 3.2:
        `ENOENT` on a missing `.tmp/` -> `errc_t::corrupt`, any other error ->
        `errc_t::io_error`), `rename` over
        `<lineage_root>/.meta/tokens/<branch>` (on failure, `unlink` the staged
        file and map `ENOENT` when `.meta/tokens/` is absent to
        `errc_t::corrupt` and any other `errno` to `errc_t::io_error`), call
        `fsync_dir(".meta/tokens")` (`ENOENT` on missing `.meta/tokens/` ->
        `errc_t::corrupt`; any other `errno`, including `EINTR` on unretried
        `close(2)`, -> `errc_t::io_error`), and return
        `(body, format_token(seq))`. Because `tmp_body` and the old
        `refs/<branch>` coexisted before `rename`, `st.st_ino` always changes on
        atomic replacement even if identical ref bytes were written back.
3. **`get_ref(branch)`:**
   - Validate `validate_branch_name(branch)` (`errc_t::invalid_argument`).
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`;
     `errc_t::io_error` on lock failure).
   - Run `ref_recovery_barrier(branch)` (propagating `errc_t::corrupt` —
     including missing `refs/`, `.meta/`, `.meta/tokens/`, or `.meta/token_seq`,
     or a stored `refs/<branch>` larger than `80` bytes — or `errc_t::io_error`
     after releasing locks).
   - If `refs/<branch>` is absent (`ENOENT`), release locks and return
     `errc_t::not_found`.
   - Otherwise invoke `read_or_repair_tok`, release locks, and return
     `ref_object_t{body, token}` (or propagate `corrupt` / `short_object` /
     `io_error`).
4. **`put_ref(branch, body, if_none_match_star_t)` (creation):**
   - Validate `validate_branch_name(branch)` and check `body` size; if `branch`
     is invalid, `body.empty()`, or `body.size() > 80`, return
     `{cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, "", ...}` before
     computing `sha256` or staging to disk.
   - Compute `digest = sha256(body)`; if OpenSSL fails, return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Stage `body` into `tmp_body` in `.tmp/` via `stage_temp_file` (`write` +
     `fsync` + `close`), recording `tmp_ino = uint64_t(st.st_ino)` via `fstat`
     before `close`. On staging failure, return
     `{cas_outcome_t::failed_pre_cas, errc_t::corrupt, "", ...}` if `.tmp/` is
     missing (`ENOENT`, section 3.2) and
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}` otherwise.
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`; on
     failure, `unlink(tmp_body)` and return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`).
   - Run `ref_recovery_barrier(branch)`:
     - On failure (`errc_t::corrupt` when `refs/`, `.meta/`, `.meta/tokens/`, or
       `.meta/token_seq` is absent/invalid, or when an existing stored
       `refs/<branch>` exceeds `80` bytes; `errc_t::io_error` when a barrier
       open or sync fails), `unlink(tmp_body)`, release locks, and return
       `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
     - If the barrier found `refs/<branch>` already present (and `<= 80` bytes),
       close the opened ref descriptor, `unlink(tmp_body)`, release locks, and
       return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref exists"}`.
   - Allocate `seq = allocate_next_token()`. On failure (`corrupt` or
     `io_error`), `unlink(tmp_body)`, release locks, and return
     `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
   - Execute exclusive directory-entry creation:
     `rc = link(tmp_body, "refs/<branch>")`, capture `saved_errno = errno` if
     `rc != 0`, and unconditionally `unlink(tmp_body)`:
     - If `rc != 0` and `saved_errno == EEXIST`, release locks and return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref exists"}`.
     - If `rc != 0` and `saved_errno != EEXIST`, release locks and return
       `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}` (section 3.2).
   - Call `fsync_dir("refs")` to make the newly linked `refs/<branch>` directory
     entry durable before writing its token binding.
   - Bind `<lineage_root>/.meta/tokens/<branch>` to `(seq, tmp_ino, *digest)` —
     where `tmp_ino` is the `uint64_t(st.st_ino)` of the newly linked ref file
     recorded via `fstat` before closing `tmp_body` — by staging the 60-byte
     `"H5OSTOK1"` record via `stage_temp_file` in `.tmp/`, atomically installing
     it with `rename(tmp_tok, ".meta/tokens/<branch>")`, and calling
     `fsync_dir(".meta/tokens")`.
   - Release `flock(lock_fd_, LOCK_UN)` and `ref_mu_`, and return
     `put_ref_result_t{ .outcome = cas_outcome_t::ok, .err = errc_t::ok, .version_token = format_token(seq), .message = "" }`
     (where `format_token(seq)` produces `"v"` + 16 lowercase hex digits per
     section 3.4).
   - **Post-`link` error and crash recovery:** Once `link(tmp_body, "refs/<branch>")`
     returns `0`, `refs/<branch>` is visible in the filesystem namespace. Any
     failure during `fsync_dir("refs")`, `.meta/tokens/<branch>` staging or
     renaming, or `fsync_dir(".meta/tokens")` must therefore release locks and
     return `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}` rather than
     `failed_pre_cas`. If the writer crashes or encounters an error after `link`
     succeeds and `refs/<branch>` survives on disk (guaranteed once
     `fsync_dir("refs")` completes), two disk states are possible:
     1. The binding is observed after recovery (the token record was installed
        before the crash or `fsync_dir(".meta/tokens")` failure): the stored
        binding already matches `refs/<branch>`'s `(st.st_ino, *digest)` with
        `seq <= last_seq`. A subsequent `get_ref(branch)` or `If-Match`
        `put_ref(branch, ...)` acquires `ref_mu_` and `flock(lock_fd_, LOCK_EX)`,
        runs `ref_recovery_barrier` (syncing `refs/<branch>`, `refs/`, and
        `.meta/tokens/`), and runs `read_or_repair_tok` (step 2), which accepts
        the matching binding as is without allocating a new sequence.
     2. No binding is observed after recovery:
        `refs/<branch>` exists with `.meta/tokens/<branch>` missing (`ENOENT`).
        A subsequent `get_ref(branch)` or `If-Match` `put_ref(branch, ...)`
        acquires `ref_mu_` and `flock(lock_fd_, LOCK_EX)`, runs
        `ref_recovery_barrier` and `read_or_repair_tok` (step 2), and — provided
        `.meta/token_seq` and `.meta/tokens/` are intact and writable —
        allocates a **new** sequence number via `allocate_next_token()` and
        writes and syncs `.meta/tokens/<branch>`, guaranteeing that no token
        seen before the crash (nor the unpersisted sequence from the crashed
        call) can ever match again.
     (A subsequent `If-None-Match: *` `put_ref(branch, ...)` acquires `ref_mu_`
     and `flock(lock_fd_, LOCK_EX)`, runs `ref_recovery_barrier`, observes that
     `refs/<branch>` already exists with size `<= 80` bytes, and returns
     `{lost, precondition_failed}` without invoking `read_or_repair_tok` or
     modifying `.meta/tokens/<branch>`.)

5. **`put_ref(branch, body, if_match_t)` (conditional advance / replacement):**
   - Validate `validate_branch_name(branch)`, `body` size, and
     `cond.expected_token`; if `branch` is invalid, `body.empty()`,
     `body.size() > 80`, or `cond.expected_token.empty()`, return
     `{cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, "", ...}` before
     computing `sha256` or staging to disk.
   - Compute `digest = sha256(body)`; if OpenSSL fails, return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Stage `body` into `tmp_body` under `<lineage_root>/.tmp/` via
     `stage_temp_file` (`write` + `fsync` + `close`), recording
     `tmp_ino = uint64_t(st.st_ino)` via `fstat` prior to `close`. Any staging
     failure attempts to unlink `tmp_body` and returns
     `{cas_outcome_t::failed_pre_cas, errc_t::corrupt, "", ...}` if `.tmp/` is
     missing (`ENOENT`, section 3.2) and
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}` otherwise.
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`). If
     locking fails, `unlink(tmp_body)` and return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Run `ref_recovery_barrier(branch)`:
     - On failure (`errc_t::corrupt` when `refs/`, `.meta/`, `.meta/tokens/`, or
       `.meta/token_seq` is absent/invalid, or when the stored `refs/<branch>`
       exceeds `80` bytes; `errc_t::io_error` when a barrier open or sync
       fails), `unlink(tmp_body)`, release locks, and return
       `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
     - If `refs/<branch>` is absent (`ENOENT`), `unlink(tmp_body)`, release
       locks, and return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref does not exist"}`.
       An `If-Match` against an absent key fails its precondition, matching S3
       conditional `PutObject` with `If-Match` on a non-existent key
       (`sections/publication.tex:168-175`).
     - If `refs/<branch>` exists, resolve its current opaque token `current_tok`
       via `read_or_repair_tok` (step 2). If `read_or_repair_tok` fails (for
       example, `.meta/tokens/<branch>` is malformed or has a digest mismatch on
       the current inode -> `corrupt`, concurrent truncation -> `short_object`,
       or OS/OpenSSL failure -> `io_error`), `unlink(tmp_body)`, release locks,
       and return `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
   - Compare `current_tok` and `cond.expected_token` byte-for-byte:
     - **Unequal (`current_tok != cond.expected_token`):** `unlink(tmp_body)`,
       release locks, and return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "version token mismatch"}`.
     - **Equal (`current_tok == cond.expected_token`):**
       1. Allocate `seq = allocate_next_token()`. On failure (`corrupt` or
          `io_error`), `refs/<branch>` is still untouched: `unlink(tmp_body)`,
          release locks, and return
          `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
       2. Atomically replace the ref via `rc = rename(tmp_body, "refs/<branch>")`.
          If `rc != 0`, capture `saved_errno = errno`, attempt
          `unlink(tmp_body)` without overriding the install error, release
          locks, and classify `saved_errno` per section 3.2:
          - If `saved_errno` is one of `EACCES`, `EPERM`, `ENOENT`, `ENOTDIR`,
            `EINVAL`, `EROFS`, `EXDEV`, `ENAMETOOLONG`, `ENOSPC`, `EDQUOT`, or
            `EBUSY` (proving `refs/<branch>` was not replaced), return
            `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
          - For any other `saved_errno` (for example `EIO`), whether
            `refs/<branch>` was replaced is indeterminate: return
            `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}`.
       3. Call `fsync_dir("refs")` to persist the replaced directory entry.
       4. Bind `<lineage_root>/.meta/tokens/<branch>` =
          `(seq, tmp_ino, *digest)` via `stage_temp_file` in `.tmp/`,
          `rename(tmp_tok, ".meta/tokens/<branch>")`, and
          `fsync_dir(".meta/tokens")`.
       5. If step 3 or step 4 fails, release locks and return
          `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}`.
       6. Release `flock(lock_fd_, LOCK_UN)` and `ref_mu_`, and return
          `{cas_outcome_t::ok, errc_t::ok, format_token(seq), ""}`.
   - **Post-`rename` error and crash recovery:** If `rename(tmp_body, "refs/<branch>")`
     returns `0` and the writer crashes or encounters an error during step 3 or
     step 4 while the replaced `refs/<branch>` survives on disk:
     - If the new binding is observed after recovery, it already matches
       `(st.st_ino, *digest)`; a subsequent
       `get_ref(branch)` or `If-Match` `put_ref(branch, ...)` holding `ref_mu_`
       and `flock(lock_fd_, LOCK_EX)` syncs `refs/` and `.meta/tokens/` in
       `ref_recovery_barrier` and accepts the matching binding as is in
       `read_or_repair_tok`.
     - If the new binding is not observed after recovery,
       `.meta/tokens/<branch>` holds the previous ref's **stale** inode
       (`rec.ref_inode != uint64_t(st.st_ino)`); a subsequent `get_ref(branch)`
       or `If-Match` `put_ref(branch, ...)` holding `ref_mu_` and
       `flock(lock_fd_, LOCK_EX)` runs `ref_recovery_barrier` and
       `read_or_repair_tok`, allocates a new sequence via
       `allocate_next_token()`, and replaces and syncs `.meta/tokens/<branch>`.

**Test hooks in `put_ref` (both forms).** Compiled only with
`OBJSTORE_ENABLE_TEST_HOOKS` ON, through `objstore/include/objstore/test_hooks.hpp`
(section 6.1): `put_ref` calls the test-only hook point `after_cas_compare`
after a successful token comparison (in step 4, the barrier finding
`refs/<branch>` absent; in step 5, `current_tok == cond.expected_token`) and
before the `link` or `rename` of `refs/<branch>`, and records lock events in
order: acquire (with its mode), `compare_ok`, `rename_done` (after a successful
`link` or `rename`), and release. With hooks OFF, no hook code, environment
read, counter, or event record exists.

#### Failure classification around the conditional commit point

*(M1 design choice mapping POSIX operations onto `cas_outcome_t` per
`poc/CHARTER.md:72,138-141` and `sections/publication.tex:184-205`.)*

In step 4, `link(tmp_body, "refs/<branch>")` is the commit point; in step 5,
`rename(tmp_body, "refs/<branch>")` is the commit point. No automatic retry is
ever performed inside `put_ref` (`sections/publication.tex:156,203`).

| Failure point | `refs/<branch>` mutated by call? | `outcome` | `err` | `version_token` |
| --- | --- | --- | --- | --- |
| Invalid `branch`, empty `body`, `body.size() > 80`, or empty `expected_token` | No | `failed_pre_cas` | `invalid_argument` | `""` |
| Pre-commit `stage_temp_file(body)` finds `.tmp/` missing (`ENOENT`) | No | `failed_pre_cas` | `corrupt` | `""` |
| Pre-commit `sha256(body)`, `stage_temp_file(body)` (any other error), or `flock(LOCK_EX)` failure | No | `failed_pre_cas` | `io_error` | `""` |
| `ref_recovery_barrier` failure: missing/invalid `refs/`, `.meta/`, `.meta/tokens/`, or `.meta/token_seq`, or stored `refs/<branch>` larger than `80` B (`corrupt`); ref/dir open or `fsync`/`fsync_dir` failure (`io_error`) | No | `failed_pre_cas` | `corrupt` or `io_error` | `""` |
| `If-None-Match: *` finds existing ref (barrier opened `refs/<branch>` with size `<= 80` B, or `link` `EEXIST`) | No | `lost` | `precondition_failed` | `""` |
| `If-Match` finds missing ref (`ENOENT`) | No | `lost` | `precondition_failed` | `""` |
| `read_or_repair_tok` fails (`corrupt` on malformed `.meta/tokens/<branch>`, in-place ref digest mismatch, or missing `.meta/tokens/` or `.tmp/` during repair; `short_object`; or `io_error`) | No | `failed_pre_cas` | `corrupt`, `short_object`, or `io_error` | `""` |
| `If-Match` observes `current_tok != expected_token` | No | `lost` | `precondition_failed` | `""` |
| `allocate_next_token` fails (`corrupt`, including a missing `.tmp/`, or `io_error`) | No | `failed_pre_cas` | `corrupt` or `io_error` | `""` |
| `rename(tmp_body, "refs/<branch>")` fails with `EACCES`, `EPERM`, `ENOENT`, `ENOTDIR`, `EINVAL`, `EROFS`, `EXDEV`, `ENAMETOOLONG`, `ENOSPC`, `EDQUOT`, or `EBUSY` | No | `failed_pre_cas` | `io_error` | `""` |
| `link(tmp_body, "refs/<branch>")` fails with `errno != EEXIST`, or `rename(tmp_body, "refs/<branch>")` fails with any other `errno` (e.g., `EIO`) | Indeterminate (may or may not have mutated) | `unknown` | `uncertain` | `""` |
| Post-`link` / post-`rename`: `fsync_dir("refs")` fails | Yes in namespace (may or may not survive crash) | `unknown` | `uncertain` | `""` |
| Post-`link` / post-`rename`: `.meta/tokens/<branch>` stage/`rename` or `fsync_dir(".meta/tokens")` fails | Yes (if the binding is observed after recovery, a later `get_ref(branch)` or `If-Match` `put_ref(branch, ...)` under `ref_mu_` + `flock(lock_fd_, LOCK_EX)` syncs the directories and accepts the matching binding as is; if the binding is missing or stale, that `get_ref` or `If-Match` `put_ref` under `ref_mu_` + `flock(lock_fd_, LOCK_EX)` repairs it via `allocate_next_token()`, provided `.meta/tokens/<branch>` is not malformed and metadata writes succeed) | `unknown` | `uncertain` | `""` |

#### Cross-process races and non-reusable tokens

Each cooperating process opens its own `local_store_t` (never sharing an
instance or `O_CLOEXEC` `lock_fd_` across `fork(2)`):

- **Two processes creating one ref (`If-None-Match: *`):** Separate
  `local_store_t` processes serialize on `flock(lock_fd_, LOCK_EX)`: the first
  runs `ref_recovery_barrier`, observes `ENOENT`, links `refs/<branch>`, syncs
  `refs/`, binds `.meta/tokens/<branch>`, syncs `.meta/tokens/`, and returns
  `ok`; the second acquires `LOCK_EX`, runs `ref_recovery_barrier`, sees
  `refs/<branch>` already present, unlinks its temporary file, and returns
  `{lost, precondition_failed}`. Even if two writers raced into `link(2)`
  simultaneously without advisory lock coordination, POSIX directory creation is
  atomic: **exactly one** `link` succeeds and the loser fails with `EEXIST`,
  returning `{lost, precondition_failed}`.
- **Two processes advancing from one token (`If-Match`):** Suppose two processes
  both read `(H_0, E_0)` via `get_ref` and concurrently call
  `put_ref(branch, H_1, if_match_t{E_0})` and
  `put_ref(branch, H_2, if_match_t{E_0})`. `flock(lock_fd_, LOCK_EX)` totally
  orders the critical sections: the first writer runs `ref_recovery_barrier`,
  observes `read_or_repair_tok == E_0`, renames its staged ref over
  `refs/<branch>`, syncs `refs/`, updates `.meta/tokens/<branch>` to `E_1`
  (`seq_1 > seq_0`), syncs `.meta/tokens/`, and returns `{ok, ok, E_1}`. The
  second writer then acquires `LOCK_EX`, runs `ref_recovery_barrier`, reads
  `current_tok == E_1 != E_0`, unlinks its staged file without modifying
  `refs/<branch>`, and returns `{lost, precondition_failed}`.
- **Tokens never repeat (permanent ABA immunity):** The RFC enforces
  non-repeating head identity at both the ref-payload layer and the store
  compare-and-swap layer:
  1. At the ref-payload layer, *"Fresh g prevents a return to an earlier head"*
     (`sections/publication.tex:36`).
  2. At the store layer, conditional updates require *"a conditional token, one
     that can never again match after the ref changes, even for a change back to
     earlier content"* (`sections/publication.tex:173-174`).

  `local_store_t` enforces this invariant independently of payload contents:
  `.meta/token_seq` is durably installed once at lineage creation
  (`last_seq = 0`) by a no-replace `link(2)` (only that first install uses
  `link(2)`; `allocate_next_token()` updates it via `rename(2)` under
  `LOCK_EX`), never re-initialized (an absent `refs/`, `.meta/`,
  `.meta/tokens/`, or `.meta/token_seq` after `open` is `errc_t::corrupt`), and
  strictly monotonic across updates, crashes, and process restarts; moreover,
  every `put_ref` creates its staged file in `.tmp/` while the old
  `refs/<branch>` still holds its inode. Consequently, even writing
  byte-for-byte identical payload bytes back to `refs/<branch>` installs a new
  inode (`tmp_ino != old_ino`) and allocates a strictly greater `seq`, producing
  a fresh token that never collides with any earlier token.

### 3.5 External base objects

*(M1 design choice implementing `poc/CHARTER.md:67-68,134-137,192`,
`sections/design.tex:143-146,198-203`, and `sections/publication.tex:164-165,270`.)*

Pinned external objects (standalone base `.h5` files in M1; `.h5.onion` sidecars
in M4) live outside `<lineage_root>/` under the required `<external_root>/`
configured at `local_store_t::open` (section 3.1). At `open`, `local_store_t`
opens `external_root` once with `O_RDONLY | O_DIRECTORY | O_CLOEXEC` (following
symlinks only for the root itself), verifies disjointness from `lineage_root` in
both directions by `(st_dev, st_ino)` ancestor walks with `openat(..., "..", ...)`
rather than path canonicalization (failing with `errc_t::invalid_argument` if
`external_root` is empty or if either root's identity equals or is an ancestor
of the other), and retains that open directory descriptor (`external_root_fd_`)
for the lifetime of the `local_store_t` instance.

1. **Key validation and symlink-free `openat` path resolution:**
   - Every external access first calls `validate_external_key(ext.key)`
     (section 2.3: 1..4096 UTF-8 bytes, no NUL, no `\`, no leading or trailing
     `/`, no `"//"`, and no `"."` or `".."` path segment). Validation failure
     returns `errc_t::invalid_argument` without filesystem I/O.
   - To prevent lexical traversal or symlink escape outside the bound
     `external_root_fd_` directory (and to prevent blocking when a path names a
     FIFO), `local_store_t` resolves `ext.key` component-by-component starting
     from the retained `external_root_fd_` descriptor using a shared helper
     `open_external_regular(ext.key)`:
     1. Set `cur_dfd = external_root_fd_` (`external_root_fd_` itself is owned
        by `local_store_t` and is never closed by `open_external_regular`).
     2. For each intermediate directory segment of `ext.key` (every `/`-delimited
        segment before the final leaf segment), call
        `openat(cur_dfd, segment, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)`
        and close the previous `cur_dfd` if `cur_dfd != external_root_fd_`
        (saving `errno` first on error): `ENOENT` returns `errc_t::not_found`;
        any other `errno` — including `ELOOP` and `ENOTDIR` (an intermediate
        symlink opened with `O_DIRECTORY | O_NOFOLLOW` fails with `ELOOP` or, on
        Linux, `ENOTDIR`, and a non-directory file fails with `ENOTDIR`) —
        returns `errc_t::io_error`.
     3. For the final leaf segment of `ext.key`, call
        `openat(cur_dfd, leaf, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)`
        and close `cur_dfd` if `cur_dfd != external_root_fd_` (saving `errno`
        first on error): `ENOENT` returns `errc_t::not_found`; `ELOOP` (leaf
        symlink) or any other `errno` returns `errc_t::io_error`.
     4. Call `fstat(fd, &st)`: if `fstat != 0`, `!S_ISREG(st.st_mode)`
        (rejecting directories, FIFOs opened non-blocking, sockets, and device
        nodes), or `st.st_size < 0`, close `fd` and return `errc_t::io_error`.
2. **External version rejection on local disk:**
   - Because POSIX directories do not retain historical object versions at a
     path, `local_store_t::capabilities().supports_external_versions` is `false`
     (section 3.1).
   - Whenever `!ext.version.empty()`, both `stat_external` and
     `get_external_range` return `errc_t::unsupported` immediately after key
     (and range-overflow) validation.
3. **`stat_external(const external_ref_t &ext)`:**
   - Validate `validate_external_key(ext.key)` (`invalid_argument`).
   - If `!ext.version.empty()`, return `errc_t::unsupported`.
   - Open and verify `(fd, st) = open_external_regular(ext.key)` (`not_found` or
     `io_error`), then close `fd`.
   - Return `object_meta_t{ .size = static_cast<std::uint64_t>(st.st_size), .version = "" }`.
4. **`get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out)`:**
   - Validate `validate_external_key(ext.key)` (`invalid_argument`).
   - Check arithmetic bounds: if `out.size() > UINT64_MAX - offset` or
     `offset + out.size() > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())`,
     return `errc_t::invalid_argument`.
   - If `!ext.version.empty()`, return `errc_t::unsupported`.
   - Open and verify `(fd, st) = open_external_regular(ext.key)` (`not_found` or
     `io_error`). Let `file_size = static_cast<std::uint64_t>(st.st_size)`.
   - Enforce exact range bounds (following section 1.3, decision 5: `not_found`
     checked before `short_object`): if `offset > file_size` or
     `out.size() > file_size - offset`, close `fd` and return
     `errc_t::short_object` (`poc/CHARTER.md:67,192`;
     `sections/design.tex:195-203`). (When `out.empty()` and
     `offset <= file_size`, close `fd` and return success.)
   - Read exactly `out.size()` bytes using a `pread(2)` loop advancing
     `offset + done` and retrying on `EINTR`:
     - If `pread` returns `0` before `done == out.size()` (the external file was
       concurrently truncated after `fstat`), close `fd` and return
       `errc_t::short_object`.
     - If `pread` returns `< 0` (non-`EINTR`), capture `saved_errno`, close
       `fd`, and return `errc_t::io_error`.
   - Close `fd` and return `result_t<void>{}`.
5. **Strict read-only invariant:**
   - `object_store_t` provides no method to create, overwrite, rename, or delete
     external objects, and `local_store_t` never opens any path under
     `<external_root>` with write flags, never creates `<external_root>`, and
     never mutates external files or directories
     (`sections/design.tex:143-146`; `sections/publication.tex:164-165,270`).

---

---

## 4. Immutable Lineage Object Byte Encodings

All multi-byte integer fields in `packs/<id>`, `nodes/<id>`, and `commits/<id>`
are encoded in **little-endian** byte order (section 1.3). Every object begins
with an 8-byte ASCII magic tag and a 16-bit format `version` (`1` in M1), zeroes
all reserved bytes, and derives its 64-character lowercase hexadecimal storage key
`<id>` as the SHA-256 digest of the **entire serialized object byte sequence**
(`poc/CHARTER.md:170-171`; `sections/design.tex:124-126`; sections 1.3 and 2.2).
Inside binary records, content-addressed object references are stored as raw
32-byte digests (`objstore::sha256_t`) and converted to/from 64-character
lowercase hex store keys via `format_hex64` / `parse_hex64` (section 2.2).
CRC-32C fields (`header_crc32c`, per-page pack CRCs, `commit_crc32c`, and ref
`crc32c`) are non-cryptographic checksums: they detect accidental storage or
memory damage only and do not provide cryptographic authentication.

Per charter requirement R7, neither radix nodes nor commits carry an
`H5FD_mem_t` allocation-type field.

Read-time validation strictly orders checks so oversized objects are rejected
before allocation and truncation is never misclassified as content corruption
(sections 1.3 and 2.1). Steps 1 to 3 apply to all three immutable object
classes (`packs/<id>`, `nodes/<id>`, `commits/<id>`) and to branch ref bodies
(`refs/<branch>`, section 4.4); steps 4 to 6 apply only to `packs`, `nodes`,
and `commits`:

1. **Existence (`errc_t::not_found`):** Missing `<kind>/<id>` (or
   `refs/<branch>`) in the store.
2. **Class size ceiling before allocation (`errc_t::corrupt`):** Whole-object
   readers pass `max_size` equal to the class maximum byte size to
   `get_immutable(kind, id, max_size)` (`301,989,952` B for packs, `12,320` B
   for nodes, `9,659` B for commits), where the effective pre-allocation limit
   is `min(max_size, class_max(kind))`; `get_ref` (via the common ref barrier)
   enforces the `80` B ceiling for ref bodies before allocation. Any stored
   object exceeding that limit fails with `errc_t::corrupt` without allocating
   or reading its payload, while concurrent truncation during the backend read
   returns `errc_t::short_object`. Because no valid header or ref can declare
   an expected length above its class maximum, an object exceeding the ceiling
   can never be a truncated prefix (`short_object`).
3. **Fixed-header or fixed-record truncation (`errc_t::short_object`):** Stored
   object length is smaller than the class's fixed header size (`64` B for
   packs, `32` B for nodes, `176` B for commits) or the fixed `80` B ref record
   size, or a requested byte range `[offset, offset + len)` exceeds the stored
   object length.
4. **Header checksum and bounds — packs, nodes, and commits only
   (`errc_t::corrupt`):** Verify `magic`, `header_crc32c` (CRC-32C Castagnoli
   checksum over all fixed-header bytes preceding the checksum field;
   section 2.2), `version == 1`, zeroed reserved fields, and header-level
   structural bounds that determine the expected object length.
5. **Checksum-verified total-length check — packs, nodes, and commits only
   (`errc_t::short_object` vs `errc_t::corrupt`):** Compare actual stored byte
   length against the expected byte length derived from the checksum-verified
   header:
   - `actual_size < expected_size` $\rightarrow$ `errc_t::short_object`
     (truncated payload, CRC table, or variable-length section).
   - `actual_size > expected_size` $\rightarrow$ `errc_t::corrupt`
     (excess trailing bytes; section 2.1).
6. **Payload integrity and semantic invariants — packs, nodes, and commits only
   (`errc_t::io_error` / `errc_t::corrupt`):** Compute whole-object SHA-256 on
   whole-object reads (propagating OpenSSL failure from `sha256` as
   `errc_t::io_error`) and compare against `<id>` (`errc_t::corrupt` on
   mismatch), then verify per-page or trailing CRC-32C checksums and
   cross-field / slot / string invariants (`errc_t::corrupt`).

Branch refs (`refs/<branch>`, section 4.4) have no separate `header_crc32c`, no
variable-length section, and no content-addressed SHA-256 key `<id>`. After
existence (`not_found`), the `80` B stored-size ceiling (`corrupt` before
allocation, or `short_object` on concurrent truncation during `get_ref`),
backend `.meta` / token-metadata and non-empty `version_token` checks
(`corrupt`), and the `< 80` B short-body check (`short_object`, such as for a
short body written through raw `put_ref`), ref validation rejects any body
`> 80` B (`corrupt`) and verifies `magic == "H5OSREF1"`,
`format_version == 1`, zeroed reserved bytes, the trailing `crc32c` over bytes
`0..75`, and non-zero `generation` and `incarnation` (all `errc_t::corrupt`).

### Common format constants and C++23 types (`include/objstore/format.hpp`)

```cpp
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/hash.hpp"

namespace objstore {

inline constexpr std::uint16_t k_format_version_v1      = 1;
inline constexpr std::uint8_t  k_min_page_log2          = 5;  // 32 B (Onion fixture)
inline constexpr std::uint8_t  k_max_page_log2          = 16; // 64 KiB
inline constexpr std::uint8_t  k_max_tree_height        = 8;  // levels 0..7
inline constexpr std::uint16_t k_node_fanout_m1         = 256;
inline constexpr std::uint64_t k_default_pack_target    = 16ULL << 20;  // 16 MiB (poc/CHARTER.md:159-160)
inline constexpr std::uint64_t k_max_pack_payload_bytes = 256ULL << 20; // 256 MiB

inline constexpr std::size_t k_pack_header_bytes   = 64;
inline constexpr std::size_t k_node_header_bytes   = 32;
inline constexpr std::size_t k_node_slot_bytes     = 48;
inline constexpr std::size_t k_node_total_bytes_m1 = k_node_header_bytes + k_node_fanout_m1 * k_node_slot_bytes; // 12320
inline constexpr std::size_t k_commit_header_bytes = 176;
inline constexpr std::size_t k_commit_crc_bytes    = 4;

inline constexpr std::uint32_t k_min_commit_var_bytes = 9;    // 4 * 2 + 1
inline constexpr std::uint32_t k_max_commit_var_bytes = 9479; // 4 * 2 + 255 + 4096 + 1024 + 4096

// Hard class byte-size ceilings enforced before allocation on whole-object reads:
inline constexpr std::size_t k_max_pack_bytes   = 301'989'952; // 64 + 8,388,608 * (32 + 4)
inline constexpr std::size_t k_max_node_bytes   = k_node_total_bytes_m1; // 12,320
inline constexpr std::size_t k_max_commit_bytes = k_commit_header_bytes + k_max_commit_var_bytes + k_commit_crc_bytes; // 9,659

struct pack_header_t {
    std::uint8_t  page_log2  = 12; // 5..16 (S = 1ULL << page_log2)
    std::uint32_t page_count = 0;  // 1 <= page_count <= (1U << (28 - page_log2))
};

enum class slot_kind_t : std::uint8_t {
    empty  = 0,
    child  = 1, // valid only at level >= 1
    page   = 2, // valid only at level == 0
    extent = 3  // reserved for M6; rejected with errc_t::corrupt in M1
};

struct node_slot_t {
    slot_kind_t   kind        = slot_kind_t::empty;
    sha256_t      object_id   = {}; // child node_id (kind==child) or pack_id (kind==page)
    std::uint64_t byte_offset = 0;  // pack byte offset (kind==page); 0 otherwise
};

struct node_t {
    std::uint8_t                               level  = 0; // 0..7
    std::uint16_t                              fanout = k_node_fanout_m1;
    std::array<node_slot_t, k_node_fanout_m1>  slots  = {};
};

inline constexpr std::uint32_t k_commit_has_parent      = 1u << 0;
inline constexpr std::uint32_t k_commit_has_base        = 1u << 1;
inline constexpr std::uint32_t k_commit_has_base_digest = 1u << 2;

struct commit_base_binding_t {
    std::string             key;     // 1..4096 B, validated via validate_external_key
    std::string             version; // 0..1024 B UTF-8 without NUL (empty on POSIX disk)
    std::uint64_t           size = 0;
    std::optional<sha256_t> sha256;  // populated iff k_commit_has_base_digest is set
};

struct commit_t {
    std::optional<sha256_t>              parent_id;
    id128_t                              op_id               = {};
    std::string                          branch;             // 1..255 B
    std::uint8_t                         page_log2           = 12;
    std::uint64_t                        eof                 = 0;
    std::uint64_t                        base_limit          = 0;
    std::optional<commit_base_binding_t> base;
    std::uint32_t                        external_pack_count = 0; // must be 0 in M1
    sha256_t                             root_node_id        = {}; // all-zero iff height == 0
    std::uint8_t                         height              = 0;  // 0..8
    std::string                          provenance;         // 0..4096 B
};

// Pure byte-level codecs (no store I/O):
result_t<std::vector<std::byte>> encode_pack(std::uint8_t page_log2,
                                             std::span<const std::byte> contiguous_pages);
result_t<pack_header_t>          decode_pack_header(std::span<const std::byte> hdr64) noexcept;

result_t<std::vector<std::byte>> encode_node(const node_t &node);
result_t<node_t>                 decode_node(std::span<const std::byte> bytes) noexcept;

result_t<std::vector<std::byte>> encode_commit(const commit_t &commit);
result_t<commit_t>               decode_commit(std::span<const std::byte> bytes) noexcept;

} // namespace objstore
```

---

### 4.1 Pack

A native pack (`packs/<id>`, `sections/design.tex:105-107`) consists of a
**64-byte fixed header** (`sections/design.tex:492-503`), followed immediately at
byte offset `64` by `page_count` contiguous logical page payloads at stride $S$,
followed by a trailing checksum table of `page_count` little-endian `uint32_t`
CRC-32C checksums (section 1.3). Keeping CRC-32C entries in a trailing array
preserves exact stride-$S$ contiguity starting at offset `64`
(`sections/design.tex:101-102,492-503`) and avoids inline framing overhead on
32-byte pages (`poc/CHARTER.md:159-162`). These CRC-32C checksums detect
accidental corruption only.

#### Pack sizing bounds

- **Logical page size $S$ (`sections/design.tex:97-99`):** Power-of-two byte size
  fixed per lineage, encoded as `page_log2` $= \log_2 S \in [5, 16]$, i.e.,
  $S = 2^{\text{page\_log2}} \in [32\,\text{B}, 65536\,\text{B}]$. New lineages
  use $S = 4096$ (`page_log2 = 12`); the public Onion fixture uses $S = 32$
  (`page_log2 = 5`, `poc/CHARTER.md:159-162`).
- **Writer target and hard format ceiling on `page_count`:** *(M1 design choice)*
  Pack writers accept a configurable target byte budget `pack_target_bytes`
  (default `16 MiB = 16,777,216` bytes, `poc/CHARTER.md:159-160`; minimum `64 + S + 4` so at least one page
  fits) and flush a pack before adding a page that would push
  `64 + page_count * (S + 4)` past `pack_target_bytes`. At the format level, the
  hard upper bound on payload bytes per pack is
  `k_max_pack_payload_bytes = 256 MiB` (`268,435,456` bytes $= 2^{28}$), yielding
  the hard page-count bound:
  $$1 \le \text{page\_count} \le 2^{28 - \text{page\_log2}}$$
  (at most `8,388,608` pages at $S = 32\,\text{B}$, `65,536` pages at
  $S = 4096\,\text{B}$, and `4,096` pages at $S = 65536\,\text{B}$). The class
  maximum valid pack size is attained at $S = 32\,\text{B}$:
  `k_max_pack_bytes` $= 64 + 8{,}388{,}608 \times (32 + 4) = 301{,}989{,}952$
  bytes ($\approx 288\,\text{MiB}$), eliminating 32-bit and 64-bit size overflow
  and bounding whole-pack reads (`get_immutable(pack, id, k_max_pack_bytes)`).

#### Fixed 64-byte pack header layout (little-endian)

| Offset | Width | Type | Field | Bounds and invariants |
| --- | --- | --- | --- | --- |
| `0` | `8` | `char[8]` | `magic` | Exact ASCII `"H5OSPAK1"` (`48 35 4f 53 50 41 4b 31`) |
| `8` | `2` | `uint16_t` | `version` | Must equal `1` |
| `10` | `1` | `uint8_t` | `page_log2` | `5 <= page_log2 <= 16` ($S = 1\text{u} \ll \text{page\_log2}$) |
| `11` | `1` | `uint8_t` | `reserved0` | Must equal `0` |
| `12` | `4` | `uint32_t` | `page_count` | `1 <= page_count <= (1u << (28 - page_log2))` |
| `16` | `44` | `uint8_t[44]` | `reserved1` | All 44 bytes must equal `0x00` |
| `60` | `4` | `uint32_t` | `header_crc32c` | CRC-32C of header bytes `0..59` |

#### Pack body layout and total size formula

For $S = 2^{\text{page\_log2}}$ and $N = \text{page\_count}$:

- **Header:** bytes `[0, 64)` (`64` bytes).
- **Page $k$ payload ($0 \le k < N$):** bytes `[64 + k * S, 64 + (k + 1) * S)`
  ($S$ bytes). Map entries store `(pack_id, byte_offset)` with
  `byte_offset = 64 + k * S` and implicit length $S$ (`sections/design.tex:101-102`).
- **CRC-32C table:** bytes `[64 + N * S, 64 + N * S + 4 * N)` ($4N$ bytes).
  Entry $k$ at offset `64 + N * S + 4 * k` (`4` bytes, `uint32_t` little-endian)
  holds `crc32c(page_k_payload)`.
- **Total pack size:**
  $$\text{pack\_bytes}(S, N) = 64 + N \cdot S + 4N = 64 + N \cdot (S + 4).$$

#### Checking a single page via range reads

Whole-pack SHA-256 (`<id>`) covers all $64 + N(S + 4)$ bytes and is verified on
write receipts and full-pack reads, **not** on single-page reads (downloading an
entire multi-megabyte pack to read one 4 KiB page would defeat ranged object-store
access; `sections/design.tex:195-197`). Given a page reference
`(pack_id_hex, byte_offset)`, expected lineage page size `page_size`
($S_{\text{lineage}}$), caller output buffer `out`, and optional decoded-header
cache `hdr_cache`, `read_pack_page` executes the following checks in exact order
(identical to section 5.3 item 3 and the section 5.4 table):

1. **Argument checks:** Validate `validate_object_id(pack_id_hex)`, verify that
   `page_size` is a power of two in `[32, 65536]`, and require
   `out.size() == page_size` (`errc_t::invalid_argument` on any violation).
2. **Header (read or cached):** If `hdr_cache != nullptr` and
   `hdr_cache->by_pack_id.find(std::string{pack_id_hex}) != hdr_cache->by_pack_id.end()`,
   use the cached decoded `pack_header_t hdr` (saving only the 64-byte header
   range read). Otherwise read bytes `[0, 64)` via
   `store.get_immutable_range(immutable_kind_t::pack, pack_id_hex, 0, hdr64)`
   (`errc_t::not_found` if missing; `errc_t::short_object` if `< 64` bytes;
   `errc_t::io_error` on I/O error; `errc_t::corrupt` if a required layout
   directory is missing).
3. **Header decode:** On a header-cache miss, decode and verify
   `hdr = decode_pack_header(hdr64)`: check `magic == "H5OSPAK1"`,
   `header_crc32c == crc32c(hdr64[0..59])`, `version == 1`, `reserved0 == 0`,
   `reserved1 == 0^44`, `5 <= page_log2 <= 16`, and
   `1 <= page_count <= (1U << (28 - page_log2))` (`errc_t::corrupt` on any
   failure). If `hdr_cache != nullptr`, store `hdr` in
   `hdr_cache->by_pack_id[std::string{pack_id_hex}]`.
4. **Stored size against expected size (every call, including cache hits):** Query
   `meta = store.stat_immutable(immutable_kind_t::pack, pack_id_hex)`
   (`errc_t::not_found` / `errc_t::io_error` / `errc_t::corrupt` for a missing
   layout directory) and compare `meta.size` against
   `expected_size = 64 + uint64_t(hdr.page_count) * ((1ULL << hdr.page_log2) + 4)`:
   - `meta.size < expected_size` $\rightarrow$ `errc_t::short_object`
   - `meta.size > expected_size` $\rightarrow$ `errc_t::corrupt`
5. **Page size match:** Require `(1ULL << hdr.page_log2) == page_size`
   (`errc_t::corrupt` if the pack header disagrees with the lineage page size).
6. **Offset alignment and index:** Require `byte_offset >= 64`,
   `(byte_offset - 64) % page_size == 0`, and
   `k = (byte_offset - 64) / page_size < hdr.page_count` (`errc_t::corrupt` on a
   misaligned or out-of-range slot offset).
7. **Payload and CRC range reads:** Read the page payload
   `[byte_offset, byte_offset + page_size)` into internal buffer `tmp_page` and
   the CRC-32C entry `[crc_offset, crc_offset + 4)` (where
   `crc_offset = 64 + uint64_t(hdr.page_count) * page_size + 4 * k`) into
   `crc_buf` via `store.get_immutable_range` (`errc_t::not_found` /
   `errc_t::short_object` / `errc_t::io_error` / `errc_t::corrupt` for a missing
   layout directory).
8. **CRC check:** Compute the checksum `crc32c(tmp_page)` and compare against the
   little-endian `uint32_t` in `crc_buf` (`errc_t::corrupt` on mismatch;
   whole-pack SHA-256 is not checked).
9. **Copy to `out`:** Copy `tmp_page` into `out` only after step 8 succeeds
   (leaving `out` unmodified on every error path).

*(Operation-count breakdown:* a cold read of page $k$ issues `stat_immutable` plus
**3** range reads—header `[0, 64)`, payload `[byte_offset, byte_offset + S)`, and
CRC entry `[crc_offset, crc_offset + 4)`. On a `hdr_cache` hit, the 64-byte header
range read is skipped, leaving `stat_immutable` plus **2** range reads—payload
and CRC entry—so subsequent truncation or trailing corruption of the stored pack
is still detected on every call.)

#### Worked example (`S = 4096`, `page_count = 3`)

Parameters: `page_log2 = 12` ($S = 4096$), `page_count = 3`, reproducing the page
offsets in `sections/design.tex:492-503`:

| Region | Byte range `[start, end)` | Hex offset | Size (B) | Contents |
| --- | --- | --- | --- | --- |
| Fixed header | `[0, 64)` | `0x0000` | `64` | `"H5OSPAK1"`, `version=1`, `page_log2=12`, `reserved0=0`, `page_count=3`, `44` zero bytes, `header_crc32c` |
| Page 0 payload | `[64, 4160)` | `0x0040` | `4096` | Contiguous page 0 data (`byte_offset = 64`) |
| Page 1 payload | `[4160, 8256)` | `0x1040` | `4096` | Contiguous page 1 data (`byte_offset = 4160`) |
| Page 2 payload | `[8256, 12352)` | `0x2040` | `4096` | Contiguous page 2 data (`byte_offset = 8256`) |
| Page 0 CRC-32C | `[12352, 12356)` | `0x3040` | `4` | `crc32c(bytes[64..4159])` (`uint32_t` LE) |
| Page 1 CRC-32C | `[12356, 12360)` | `0x3044` | `4` | `crc32c(bytes[4160..8255])` (`uint32_t` LE) |
| Page 2 CRC-32C | `[12360, 12364)` | `0x3048` | `4` | `crc32c(bytes[8256..12351])` (`uint32_t` LE) |

Total pack size: $64 + 3 \times 4096 + 3 \times 4 = 64 + 12288 + 12 = \mathbf{12{,}364\text{ bytes}}$ (`0x304c`).

---

### 4.2 Node

#### M8.9 adaptive serialization (current format)

This section supersedes the M1 dense-only rules and examples below, including
fixed-length assumptions in the M1 I/O and test tables. A decoded node still
has 256 slots. Only serialization changes. Writers choose the encoding from
the number `n` of nonempty slots, not from the number of edits. Readers accept
both encodings in the same tree without rewriting existing objects.

| Header offset | Width (bytes) | Field | Encoding 1 (dense) | Encoding 2 (bitmap) |
| --- | --- | --- | --- | --- |
| 0 | 8 | Magic | `H5OSNOD1` | Same |
| 8 | 2 | Version | 1 or 2, as determined by slots | Same |
| 10 | 1 | Level | 0 to 7 | Same |
| 11 | 1 | Slot encoding | 1 | 2 |
| 12 | 2 | Fanout | 256 | 256 |
| 14 | 2 | Count | Zero | `n` from 0 to 255 |
| 16 | 4 | Bitmap CRC-32C | Zero | CRC-32C of bytes 32 through 63 |
| 20 | 8 | Reserved | All zero | All zero |
| 28 | 4 | Header CRC-32C | CRC-32C of bytes 0 through 27 | Same |

All integers are little-endian. Both encodings use the same 48-byte records.

- **Dense:** Emit only for `n = 256`. Store all slots at `32 + 48*i` for a
  total of 12,320 bytes. Legacy dense nodes with empty slots remain valid
  under the original rules, including rejection of all-empty dense nodes.
- **Bitmap:** For `n < 256`, store a 32-byte occupancy bitmap at offset 32.
  Index `i` uses bit `i % 8` of byte `32 + i / 8` (integer division, least
  significant bit first). A clear bit supplies an all-zero decoded slot and
  consumes no record. Store one **nonempty** record per set bit, in ascending
  index order, starting at offset 64. Total length is `64 + 48*n` bytes.
  Thus the three-page example below now has bitmap byte `07` followed by
  31 zero bytes and three records at 64, 112 and 160, for 208 bytes total.
  Zero entries encode as a version 1 header and an all-zero bitmap (64 bytes).
  The empty committed map still uses height zero and no root node.

Version is independent of encoding. Native pages and child pointers alone use
version 1. Version 2 requires an external page (tag 4 at level 0) or an extent
(native tag 4 or external tag 5 at level 1). Tag 3 remains reserved. Only
`decode_node_with_extents` with `page_log2 = 12` accepts extents. All existing
level, padding, nonzero ID, offset, alignment and range checks still apply.
Even omitted empty slots must have zero ID and offset on input.

`valid_node_size` tests only whether a length is possible. Require a complete
32-byte header (`short_object` otherwise). Validate the header CRC and all
header fields before using the encoding and count to derive the exact length.
A shorter body is `short_object` even if its size fits another count. Trailing
bytes, malformed headers, bitmap CRC or population mismatches, and invalid
records are `corrupt`. Validate the bitmap before consuming any records.
The whole-object digest and receipt size use the actual serialized bytes, not
an expanded node or a re-encoding. Re-encoding a partial legacy dense node
changes its ID; reading it does not.

#### Original M1 dense specification and worked example

A radix-tree node (`nodes/<id>`, `sections/design.tex:136`) comprises a **32-byte
fixed header** followed by `fanout` (`256` in M1; `poc/CHARTER.md:159-162`)
fixed-width **48-byte slot records**.

#### Why 48 bytes per slot (reconciling `sections/design.tex:342`)

*(M1 design choice)* A `page` slot carries a 32-byte binary `pack_id` plus an
8-byte `uint64_t byte_offset` (`40` bytes of raw payload *before* the slot-kind
tag). Adding the 1-byte `kind` discriminator yields a 41-byte minimum; padding
that tag with 7 reserved zero bytes aligns `object_id` (`+8`) and `byte_offset`
(`+40`) on 8-byte boundaries and makes every slot **48 bytes**, matching the
RFC's `"48 B/slot"` sizing assumption (`sections/design.tex:342`) to the exact
byte (`256 * 48 = 12,288` bytes of slots, `12,320` bytes total per node). The 7
reserved bytes also leave room in future prototypes (e.g., M4 external pack table
indices or M6 extent metadata) without changing slot stride.

#### Fixed 32-byte node header layout (little-endian)

| Offset | Width | Type | Field | Bounds and invariants |
| --- | --- | --- | --- | --- |
| `0` | `8` | `char[8]` | `magic` | Exact ASCII `"H5OSNOD1"` (`48 35 4f 53 4e 4f 44 31`) |
| `8` | `2` | `uint16_t` | `version` | Must equal `1` |
| `10` | `1` | `uint8_t` | `level` | `0 <= level <= 7` (`0` = leaf page slots; bounded by `height <= 8`) |
| `11` | `1` | `uint8_t` | `slot_encoding` | Must equal `1` (v1 48-byte tagged slot record) |
| `12` | `2` | `uint16_t` | `fanout` | Must equal `256` (`0x0100`) in M1 |
| `14` | `14` | `uint8_t[14]` | `reserved` | All 14 bytes must equal `0x00` |
| `28` | `4` | `uint32_t` | `header_crc32c` | CRC-32C of header bytes `0..27` |

#### Fixed 48-byte slot record layout (`i = 0 .. 255`)

Slot $i$ occupies bytes `[32 + 48 * i, 32 + 48 * (i + 1))`:

| Slot offset | Width | Type | Field | Rule by `kind` |
| --- | --- | --- | --- | --- |
| `+0` | `1` | `uint8_t` | `kind` | `0` = empty, `1` = child, `2` = page, `3` = extent (reserved for M6; rejected in M1), `4..255` = invalid |
| `+1` | `7` | `uint8_t[7]` | `reserved` | Must be all `0x00` for every `kind` in M1 |
| `+8` | `32` | `sha256_t` | `object_id` | `empty`: `0x00 * 32`; `child`: non-zero 32-byte child node SHA-256; `page`: non-zero 32-byte native pack SHA-256 |
| `+40` | `8` | `uint64_t` | `byte_offset` | `empty` / `child`: `0`; `page`: pack payload offset (`64 <= byte_offset <= 64 + k_max_pack_payload_bytes - 32`, `(byte_offset - 64) % 32 == 0`) |

Total (and class maximum) node size in M1:
$$\text{node\_bytes} = 32 + 256 \times 48 = 32 + 12{,}288 = \mathbf{12{,}320\text{ bytes}}\quad(\texttt{0x3020}).$$

#### Node structural and decode rules

1. **Length and digests:** Nodes are read whole via
   `get_immutable(immutable_kind_t::node, node_id, k_max_node_bytes)` with
   `k_max_node_bytes = 12,320` (effective limit
   `min(max_size, class_max(node)) = 12,320` B).
   - Missing object $\rightarrow$ `errc_t::not_found`.
   - Stored size `> 12,320` bytes $\rightarrow$ `errc_t::corrupt` before
     allocation.
   - Concurrent truncation during the backend read, or `< 32` bytes
     $\rightarrow$ `errc_t::short_object` (OS/transport failure $\rightarrow$
     `errc_t::io_error`).
   - Invalid `magic`, `header_crc32c` checksum, `version != 1`, `level > 7`,
     `slot_encoding != 1`, `fanout != 256`, or non-zero `reserved` $\rightarrow$
     `errc_t::corrupt`.
   - `< 12,320` bytes $\rightarrow$ `errc_t::short_object`; `> 12,320` bytes
     $\rightarrow$ `errc_t::corrupt`.
   - Compute `digest = sha256(node_bytes)` (`errc_t::io_error` if OpenSSL hashing
     fails); `*digest != *parse_hex64(node_id)` $\rightarrow$ `errc_t::corrupt`.
2. **Level-kind separation and slot fields:**
   - At `level == 0`, every slot must have `kind` $\in \{0\text{ (empty)}, 2\text{ (page)}\}$.
     A `child` slot (`kind == 1`) at `level == 0` raises `errc_t::corrupt`.
   - At `level >= 1` (`1..7`), every slot must have `kind` $\in \{0\text{ (empty)}, 1\text{ (child)}\}$.
     A `page` slot (`kind == 2`) at `level >= 1` raises `errc_t::corrupt`.
   - Any `extent` slot (`kind == 3`, reserved for M6; `poc/CHARTER.md:73,161-169,197`)
     or unknown `kind >= 4` raises `errc_t::corrupt` in M1.
   - Every `empty` slot has all-zero `reserved`, all-zero `object_id`, and
     `byte_offset == 0`; every `child` or `page` slot has all-zero `reserved` and
     non-zero `object_id` (`!is_all_zero(object_id)`), with `byte_offset == 0` for
     `child` and `64 <= byte_offset <= 64 + k_max_pack_payload_bytes - 32` with
     `(byte_offset - 64) % 32 == 0` for `page` (`errc_t::corrupt` otherwise).
3. **Empty-node rule:** *(M1 design choice)* **All-empty nodes are forbidden
   everywhere**, including at the root (`non_empty_slots >= 1`, otherwise
   `errc_t::corrupt`). An empty committed map is represented exclusively in the
   commit header by `height = 0` and `root_node_id = 0x00 * 32` (see §4.3).
   Forbidding materialized all-empty nodes keeps `decode_node` stateless
   (validity never depends on whether a caller reached the node from a commit
   root or an interior child pointer) and guarantees a unique canonical encoding
   for empty maps.

#### Worked example (leaf node mapping 3 pages)

A leaf node (`level = 0`, `fanout = 256`) mapping logical pages `0`, `1`, and `2`
to the 3-page pack `<P>` from §4.1, with slots `3..255` empty:

| Region | Byte range `[start, end)` | Hex offset | Size (B) | Contents |
| --- | --- | --- | --- | --- |
| Fixed header | `[0, 32)` | `0x0000` | `32` | `"H5OSNOD1"`, `version=1`, `level=0`, `slot_encoding=1`, `fanout=256`, `14` zero bytes, `header_crc32c` |
| Slot 0 (`page`) | `[32, 80)` | `0x0020` | `48` | `+0`: `kind=2`; `+1..+7`: `0`; `+8..+39`: `P` (32 B); `+40..+47`: `byte_offset=64` |
| Slot 1 (`page`) | `[80, 128)` | `0x0050` | `48` | `+0`: `kind=2`; `+1..+7`: `0`; `+8..+39`: `P` (32 B); `+40..+47`: `byte_offset=4160` |
| Slot 2 (`page`) | `[128, 176)` | `0x0080` | `48` | `+0`: `kind=2`; `+1..+7`: `0`; `+8..+39`: `P` (32 B); `+40..+47`: `byte_offset=8256` |
| Slots `3..254` (`empty`) | `[176, 12272)` | `0x00b0` | `12096` | `252` slots $\times$ `48` zero bytes (`kind=0`) |
| Slot `255` (`empty`) | `[12272, 12320)` | `0x2ff0` | `48` | `48` zero bytes (`kind=0`) |

Total node size: $32 + 256 \times 48 = \mathbf{12{,}320\text{ bytes}}$ (`0x3020`).

---

### 4.3 Commit

A commit object (`commits/<id>`, `sections/design.tex:150-172`) serializes the
immutable hashed commit body as:

1. a **176-byte fixed header** protected by the `header_crc32c` checksum
   (covering `var_section_bytes`, the total byte length of the variable tail),
2. **four `uint16_t`-length-prefixed variable fields** (`branch`, `base_key`,
   `base_version`, `provenance`), and
3. a **4-byte trailing `commit_crc32c`** checksum over all preceding bytes.

#### Why include both `header_crc32c` and trailing `commit_crc32c` alongside SHA-256

*(M1 design choice)* `commits/<id>` is always fetched whole and content-addressed
by `<id>`, the 64-character lowercase hex SHA-256 digest of the whole serialized
commit (sections 1.3 and 3.3), so `store_io` verifies the full SHA-256 against
`<id>` on every `read_commit(store, id)`. Adding the 4-byte `header_crc32c` and
4-byte trailing `commit_crc32c` checksums (8 bytes total per transaction;
detecting accidental damage only) provides two properties that whole-object
SHA-256 alone cannot:

1. **`short_object` versus `corrupt` separation on variable-tail truncation:**
   `header_crc32c` checks `var_section_bytes` inside the 176-byte prefix *before*
   `actual_size` is compared to `180 + var_section_bytes`. If a commit is
   truncated mid-string, `actual_size < expected_size` deterministically returns
   `errc_t::short_object` rather than failing a whole-object SHA-256 check with
   `errc_t::corrupt`; conversely, accidental bit-rot in `var_section_bytes` fails
   `header_crc32c` with `errc_t::corrupt` rather than misreporting `short_object`.
2. **Checksummed standalone buffer decode:** `decode_commit(bytes)` (used by unit
   tests, diagnostics, and write-side round-trip checks without an out-of-band
   `<id>`) still detects accidental bit errors inside variable strings such as
   `base_key` or `branch` via `commit_crc32c`.

Because `<id>` is the SHA-256 of the entire `180 + var_section_bytes` object, both
CRCs are themselves covered by the commit ID digest.

#### Fixed 176-byte commit header layout (little-endian)

Flag bits in `flags` (`uint32_t`):
- `k_commit_has_parent      = 1u << 0` (`0x00000001`)
- `k_commit_has_base        = 1u << 1` (`0x00000002`)
- `k_commit_has_base_digest = 1u << 2` (`0x00000004`)
- Bits `3..31` (`~0x7u`): reserved, must be `0`.

| Offset | Width | Type | Field | Bounds and invariants |
| --- | --- | --- | --- | --- |
| `0` | `8` | `char[8]` | `magic` | Exact ASCII `"H5OSCOM1"` (`48 35 4f 53 43 4f 4d 31`) |
| `8` | `2` | `uint16_t` | `version` | Must equal `1` |
| `10` | `1` | `uint8_t` | `page_log2` | `5 <= page_log2 <= 16` ($S = 1\text{u} \ll \text{page\_log2}$) |
| `11` | `1` | `uint8_t` | `height` | `0 <= height <= 8` (`0` = empty radix map; `1..8` = root at `level = height - 1`) |
| `12` | `4` | `uint32_t` | `flags` | `(flags & ~0x7u) == 0`; `has_base_digest` requires `has_base` |
| `16` | `32` | `sha256_t` | `parent_id` | All-zero iff `!has_parent`; non-zero iff `has_parent` (single parent, no merges; `sections/design.tex:150-172`) |
| `48` | `16` | `id128_t` | `op_id` | Fresh operation ID; must be non-zero (`!is_all_zero(op_id)`) |
| `64` | `8` | `uint64_t` | `eof` | Logical EOF in bytes (`0 <= eof <= UINT64_MAX`) |
| `72` | `8` | `uint64_t` | `base_limit` | `base_limit <= eof` (`sections/design.tex:150-172`); must be `0` when `!has_base` |
| `80` | `32` | `sha256_t` | `root_node_id` | Empty map encoding: all-zero (`0x00 * 32`) iff `height == 0`; non-zero iff `1 <= height <= 8` |
| `112` | `8` | `uint64_t` | `base_size` | Must be `0` when `!has_base`; must satisfy `base_size >= base_limit` when `has_base` (`sections/design.tex:143-146,150-172`) |
| `120` | `32` | `sha256_t` | `base_digest` | Optional SHA-256 of base (`sections/design.tex:197-203`): all-zero iff `!has_base_digest`; non-zero iff `has_base_digest` |
| `152` | `4` | `uint32_t` | `external_pack_count` | Must equal `0` in M1 (`sections/design.tex:150-172`; non-zero belongs to M4) |
| `156` | `4` | `uint32_t` | `var_section_bytes` | Byte length of variable section: `9 <= var_section_bytes <= 9479` |
| `160` | `12` | `uint8_t[12]` | `reserved` | All 12 bytes must equal `0x00` |
| `172` | `4` | `uint32_t` | `header_crc32c` | CRC-32C of header bytes `0..171` |

#### Variable-length section (`[176, 176 + var_section_bytes)`) and trailing CRC

Immediately following offset `176`, four fields appear in fixed order, each
encoded as `uint16_t byte_len` (little-endian) followed by `byte_len` raw string
bytes (no NUL terminator):

| Order | Prefix | Payload | Length and content bounds |
| --- | --- | --- | --- |
| 1. `branch` | `uint16_t branch_len` | `char[branch_len]` | `1 <= branch_len <= 255`; must pass `validate_branch_name` (`[A-Za-z0-9._-]+`, first char `!= '.'`, single segment; section 2.3) |
| 2. `base_key` | `uint16_t base_key_len` | `char[base_key_len]` | If `!has_base`: `base_key_len == 0`. If `has_base`: `1 <= base_key_len <= 4096` and must pass `validate_external_key` (UTF-8, no NUL/`'\\'`, no leading/trailing `'/'`, no `"//"`, no `"."`/`".."` segment; section 2.3) |
| 3. `base_version` | `uint16_t base_version_len` | `char[base_version_len]` | If `!has_base`: `base_version_len == 0`. If `has_base`: `0 <= base_version_len <= 1024`, valid UTF-8 with no `0x00` byte (empty on unversioned POSIX stores) |
| 4. `provenance` | `uint16_t provenance_len` | `char[provenance_len]` | `0 <= provenance_len <= 4096`, valid UTF-8 with no `0x00` byte; informational only (`sections/design.tex:150-172`) |

**Decoder string cursor rule:** Let `cursor = 176` and
`var_end = 176 + std::size_t(var_section_bytes)` (evaluated only after checks
confirm `bytes.size() == 180 + std::size_t(var_section_bytes)`). The decoder must
never read past `var_end` (`176 + var_section_bytes`), so it can never stray into
the 4-byte trailing `commit_crc32c` or beyond the buffer:
1. Before reading each `uint16_t` length prefix `len`, verify
   `var_end - cursor >= 2` (if fewer than 2 bytes remain, return
   `errc_t::corrupt`), decode little-endian `len`, and advance `cursor += 2`.
2. Before reading each `len`-byte string payload, verify
   `var_end - cursor >= len` (if fewer than `len` bytes remain, return
   `errc_t::corrupt`), slice `bytes[cursor .. cursor + len)`, and advance
   `cursor += len`.
3. After decoding all four fields, require `cursor == var_end` (equivalently,
   `8 + branch_len + base_key_len + base_version_len + provenance_len == var_section_bytes`;
   otherwise return `errc_t::corrupt`).

Immediately after `provenance` at offset `176 + var_section_bytes`:

| Offset | Width | Type | Field | Bounds and invariants |
| --- | --- | --- | --- | --- |
| `176 + var_section_bytes` | `4` | `uint32_t` | `commit_crc32c` | CRC-32C of bytes `0 .. (176 + var_section_bytes - 1)` |

Total commit size and class-maximum arithmetic:
- Minimum variable section: `4 * 2` (four `uint16_t` prefixes) `+ 1` (minimum
  `branch_len`) `+ 0 + 0 + 0 = 9` bytes $\Rightarrow$ minimum commit size
  `176 + 9 + 4 = 189` bytes.
- Maximum variable section (`k_max_commit_var_bytes`):
  `(2 + 255) + (2 + 4,096) + (2 + 1,024) + (2 + 4,096) = 257 + 4,098 + 1,026 + 4,098 = 9,479`
  bytes (equivalently `8 + 255 + 4,096 + 1,024 + 4,096 = 9,479` bytes).
- Class maximum commit size (`k_max_commit_bytes`):
  `176` (fixed header) `+ 9,479` (`k_max_commit_var_bytes`) `+ 4` (`commit_crc32c`)
  `= 9,659` bytes, passed to `get_immutable(commit, id, k_max_commit_bytes)`
  (effective limit `min(max_size, class_max(commit)) = 9,659` B) to reject
  oversized objects with `errc_t::corrupt` before allocation.

$$\text{commit\_bytes} = 180 + \text{var\_section\_bytes} = 188 + \text{branch\_len} + \text{base\_key\_len} + \text{base\_version\_len} + \text{provenance\_len}\quad(\in [189, 9659]\text{ B}).$$

#### Complete commit decode rules and error mapping

| Check (evaluated in order) | Violation condition | Error raised |
| --- | --- | --- |
| 1. Store lookup & class ceiling | `commits/<id>` absent; (on `read_commit`) stored size `> 9,659` B exceeding `min(max_size, class_max(commit))` in `get_immutable(commit, id, 9659)` before allocation; concurrent truncation during backend read; or I/O error | `errc_t::not_found` / `errc_t::corrupt` / `errc_t::short_object` / `errc_t::io_error` |
| 2. Fixed-header availability | `bytes.size() < 176` | `errc_t::short_object` |
| 3. Fixed-header magic & CRC | `magic != "H5OSCOM1"` or `header_crc32c != crc32c(bytes[0..171])` | `errc_t::corrupt` |
| 4. Fixed-header field bounds | `version != 1`, `page_log2` $\notin [5,16]$, `height > 8`, `(flags & ~0x7u) != 0`, `reserved != 0^12`, `external_pack_count != 0`, or `var_section_bytes` $\notin [9, 9479]$ | `errc_t::corrupt` |
| 5. Checksum-verified total size (short) | `bytes.size() < 180 + var_section_bytes` | `errc_t::short_object` |
| 6. Checksum-verified total size (excess) | `bytes.size() > 180 + var_section_bytes` | `errc_t::corrupt` |
| 7. Whole-object SHA-256 & trailing CRC | On `read_commit`: `digest = sha256(bytes)` fails (`io_error`) or `*digest != *parse_hex64(id)` (`corrupt`); on all decodes: `commit_crc32c != crc32c(bytes[0..175+var_section_bytes])` (`corrupt`) | `errc_t::io_error` / `errc_t::corrupt` |
| 8. Parent & operation invariants | `is_all_zero(op_id)`, `(has_parent && is_all_zero(parent_id))`, or `(!has_parent && !is_all_zero(parent_id))` | `errc_t::corrupt` |
| 9. Empty-map / root invariants | `(height == 0) != is_all_zero(root_node_id)` | `errc_t::corrupt` |
| 10. Base & `base_limit` invariants | `base_limit > eof`; `(!has_base && (base_limit != 0 \|\| base_size != 0))`; `(has_base && base_size < base_limit)`; `(has_base_digest && (!has_base \|\| is_all_zero(base_digest)))`; or `(!has_base_digest && !is_all_zero(base_digest))` | `errc_t::corrupt` |
| 11. Variable framing & string bounds | With `cursor = 176` and `var_end = 176 + var_section_bytes`: before each `uint16_t` prefix `var_end - cursor < 2`, before each string `var_end - cursor < len` (never reading past `176 + var_section_bytes`), after fourth string `cursor != var_end` (`8 + branch_len + base_key_len + base_version_len + provenance_len != var_section_bytes`), `branch` fails `validate_branch_name`, `(!has_base && (base_key_len != 0 \|\| base_version_len != 0))`, `(has_base && base_key` fails `validate_external_key)`, `base_version_len > 1024`, `provenance_len > 4096`, or NUL/invalid UTF-8 in `base_version`/`provenance` | `errc_t::corrupt` |

#### Worked example (root commit pinning `data/big.h5` of 40,960 bytes, empty map, branch `main`)

Parameters: root commit (`has_parent = 0`), default page size $S = 4096$
(`page_log2 = 12`), pinned unversioned base `data/big.h5` (`11` bytes,
`has_base = 1`, `base_version = ""`), no recorded base digest
(`has_base_digest = 0`), `base_size = 40960` (`0xa000`), `eof = 40960`,
`base_limit = 40960`, empty radix map (`height = 0`, `root_node_id = 0x00 * 32`),
`branch = "main"` (`4` bytes), `provenance = ""` (`0` bytes). Variable section
length: `2 + 4 + 2 + 11 + 2 + 0 + 2 + 0 = 23` bytes.

| Byte range `[start, end)` | Width | Field | Encoded value (little-endian) |
| --- | --- | --- | --- |
| `[0, 8)` | `8` | `magic` | `"H5OSCOM1"` (`48 35 4f 53 43 4f 4d 31`) |
| `[8, 10)` | `2` | `version` | `1` (`01 00`) |
| `[10, 11)` | `1` | `page_log2` | `12` (`0c`, $S = 4096$) |
| `[11, 12)` | `1` | `height` | `0` (`00`, empty map) |
| `[12, 16)` | `4` | `flags` | `0x00000002` (`02 00 00 00`, `k_commit_has_base`) |
| `[16, 48)` | `32` | `parent_id` | `32` zero bytes |
| `[48, 64)` | `16` | `op_id` | Non-zero 16-byte CSPRNG ID from `mint_id128()` |
| `[64, 72)` | `8` | `eof` | `40960` (`00 a0 00 00 00 00 00 00`) |
| `[72, 80)` | `8` | `base_limit` | `40960` (`00 a0 00 00 00 00 00 00`) |
| `[80, 112)` | `32` | `root_node_id` | `32` zero bytes (canonical empty map) |
| `[112, 120)` | `8` | `base_size` | `40960` (`00 a0 00 00 00 00 00 00`) |
| `[120, 152)` | `32` | `base_digest` | `32` zero bytes |
| `[152, 156)` | `4` | `external_pack_count` | `0` (`00 00 00 00`) |
| `[156, 160)` | `4` | `var_section_bytes` | `23` (`17 00 00 00`) |
| `[160, 172)` | `12` | `reserved` | `12` zero bytes |
| `[172, 176)` | `4` | `header_crc32c` | `crc32c(bytes[0..171])` |
| `[176, 178)` | `2` | `branch_len` | `4` (`04 00`) |
| `[178, 182)` | `4` | `branch` | `"main"` (`6d 61 69 6e`) |
| `[182, 184)` | `2` | `base_key_len` | `11` (`0b 00`) |
| `[184, 195)` | `11` | `base_key` | `"data/big.h5"` (`64 61 74 61 2f 62 69 67 2e 68 35`) |
| `[195, 197)` | `2` | `base_version_len` | `0` (`00 00`) |
| `[197, 199)` | `2` | `provenance_len` | `0` (`00 00`) |
| `[199, 203)` | `4` | `commit_crc32c` | `crc32c(bytes[0..198])` |

Total commit size: $176 + 23 + 4 = \mathbf{203\text{ bytes}}$ (`0x00cb`), stored
under `commits/<format_hex64(*sha256(bytes[0..202]))>` with zero node or pack
objects allocated.

### 4.4 Ref encoding

*(Experimental M1 encoding per `poc/CHARTER.md:7,171-174` and section 1.3, decision 4,
implementing `sections/publication.tex:20-21,136-140`.)*

A branch ref `<lineage_root>/refs/<branch>` stores an **80-byte**, fixed-size,
little-endian binary payload encoding $H = (C, g, i)$ (class maximum `80` bytes:
raw `put_ref` rejects bodies over `80` bytes with `errc_t::invalid_argument`
before staging; a stored ref body over `80` bytes is rejected as
`errc_t::corrupt` by the backend ref barrier before allocation and by the typed
ref reader). A ref body shorter than 80 bytes returned successfully by `get_ref`
is rejected by the typed reader as `short_object`.
Per the RFC, the ref carries *"the tip commit C, a generation g that is fresh
at every advance, and an incarnation i that is fresh when the branch is
created"*
(`sections/publication.tex:20-21`):

- **Branch creation (`If-None-Match: *`):** Mint fresh `g = mint_id128()` and
  fresh `i = mint_id128()`, and set `C` to the initial tip commit digest
  (`sections/publication.tex:136-140`).
- **Branch advance (`If-Match`):** Preserve the branch's existing incarnation
  `i` unchanged from the decoded prior ref head, mint a fresh generation
  `g = mint_id128()`, and set `C` to the new tip commit digest
  (`sections/publication.tex:136-140`).

#### Binary layout (80 bytes total, little-endian)

| Offset | Width | Type | Field | Constraints |
| --- | --- | --- | --- | --- |
| `0` | `8` | `char[8]` | `magic` | ASCII `"H5OSREF1"` (`48 35 4f 53 52 45 46 31`) |
| `8` | `2` | `uint16_t` | `format_version` | Little-endian `1` (`01 00`) |
| `10` | `1` | `uint8_t` | `reserved_flags` | `0` (`00`; must be zero) |
| `11` | `1` | `uint8_t` | `reserved_pad` | `0` (`00`; must be zero) |
| `12` | `32` | `uint8_t[32]` | `tip_commit_id` | Binary 32-byte SHA-256 digest of tip commit $C$ (`sha256_t`) |
| `44` | `16` | `uint8_t[16]` | `generation` | 128-bit generation $g$ from `mint_id128()` (`id128_t`); must not be all-zero |
| `60` | `16` | `uint8_t[16]` | `incarnation` | 128-bit incarnation $i$ from `mint_id128()` (`id128_t`); must not be all-zero |
| `76` | `4` | `uint32_t` | `crc32c` | Little-endian CRC-32C (`objstore::crc32c`) over bytes `0..75` |

Offset check: `8 + 2 + 1 + 1 + 32 + 16 + 16 + 4 = 80` bytes (byte offsets
`0..79`).

#### In-memory type and codec contract

```cpp
inline constexpr std::size_t k_ref_encoded_size = 80;
inline constexpr std::size_t k_max_ref_bytes    = k_ref_encoded_size; // 80

struct ref_head_t {
    sha256_t tip_commit_id = {}; // C: 32-byte binary SHA-256 commit identifier
    id128_t  generation    = {}; // g: 16-byte CSPRNG generation (non-zero)
    id128_t  incarnation   = {}; // i: 16-byte CSPRNG branch incarnation (non-zero)

    bool operator==(const ref_head_t &) const noexcept = default;
};

result_t<std::array<std::byte, k_ref_encoded_size>> encode_ref(const ref_head_t &head) noexcept;
result_t<ref_head_t>                                decode_ref(std::span<const std::byte> bytes) noexcept;
```

- **Encode checks (`encode_ref`):**
  - If `is_all_zero(head.generation)` or `is_all_zero(head.incarnation)`, fail
    with `errc_t::invalid_argument` so a writer can never serialize an
    undecodable ref.
  - Serialize bytes `0..75` in little-endian order with `magic = "H5OSREF1"`,
    `format_version = 1`, `reserved_flags = 0`, and `reserved_pad = 0`, then
    append `crc32c(bytes[0..75])` in little-endian byte order at `76..79`.

- **Decode checks (`decode_ref`, ordered per section 1.3, decision 5):**
  1. **Truncated size:** If `bytes.size() < 80`, return `errc_t::short_object`.
  2. **Excess trailing bytes:** If `bytes.size() > 80`, return `errc_t::corrupt`.
  3. **Magic:** If `bytes[0..7] != "H5OSREF1"`, return `errc_t::corrupt`.
  4. **Format version:** Read little-endian `uint16_t` at `8..9`; if `!= 1`,
     return `errc_t::corrupt`.
  5. **Reserved fields:** If `bytes[10] != 0x00` or `bytes[11] != 0x00`, return
     `errc_t::corrupt`.
  6. **Checksum:** Read little-endian `uint32_t` at `76..79`; if
     `!= crc32c(bytes[0..75])`, return `errc_t::corrupt` (CRC-32C detects
     accidental corruption only).
  7. **Non-zero generation:** Copy `bytes[44..59]` into `generation`; if
     `is_all_zero(generation)`, return `errc_t::corrupt`.
  8. **Non-zero incarnation:** Copy `bytes[60..75]` into `incarnation`; if
     `is_all_zero(incarnation)`, return `errc_t::corrupt`.
  9. Copy `bytes[12..43]` into `tip_commit_id` and return `ref_head_t`.

#### Worked 80-byte example

Suppose a newly created branch ref binds:
- `tip_commit_id` ($C$) = `9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08`
- `generation` ($g$) = `0123456789abcdef0123456789abcdef`
- `incarnation` ($i$) = `fedcba9876543210fedcba9876543210`

The Castagnoli CRC-32C over bytes `0..75` is `0xe4a3f4ee`, serialized in
little-endian order at bytes `76..79` as `ee f4 a3 e4`. Every byte offset of the
80-byte record is:

| Byte offsets | HexOffset | Width | Field | Encoded bytes (hex) |
| --- | --- | --- | --- | --- |
| `0..7` | `0x00..0x07` | `8` | `magic` | `48 35 4f 53 52 45 46 31` (`"H5OSREF1"`) |
| `8..9` | `0x08..0x09` | `2` | `format_version` | `01 00` (`uint16_t(1)`, little-endian) |
| `10` | `0x0a` | `1` | `reserved_flags` | `00` |
| `11` | `0x0b` | `1` | `reserved_pad` | `00` |
| `12..43` | `0x0c..0x2b` | `32` | `tip_commit_id` ($C$) | `9f 86 d0 81 88 4c 7d 65 9a 2f ea a0 c5 5a d0 15 a3 bf 4f 1b 2b 0b 82 2c d1 5d 6c 15 b0 f0 0a 08` |
| `44..59` | `0x2c..0x3b` | `16` | `generation` ($g$) | `01 23 45 67 89 ab cd ef 01 23 45 67 89 ab cd ef` |
| `60..75` | `0x3c..0x4b` | `16` | `incarnation` ($i$) | `fe dc ba 98 76 54 32 10 fe dc ba 98 76 54 32 10` |
| `76..79` | `0x4c..0x4f` | `4` | `crc32c` | `ee f4 a3 e4` (`uint32_t(0xe4a3f4ee)`, little-endian) |

Illustrative hex dump of the first 16 bytes (`0x00..0x0f`, covering `magic`,
`format_version`, `reserved_flags`, `reserved_pad`, and the first 4 bytes of
`tip_commit_id`):

```text
Offset  00 01 02 03 04 05 06 07  08 09 0a 0b 0c 0d 0e 0f  ASCII
0x0000  48 35 4f 53 52 45 46 31  01 00 00 00 9f 86 d0 81  |H5OSREF1........|
```

---

## 5. Typed store I/O and integrity checks (`include/objstore/store_io.hpp`)

`store_io.hpp` binds the pure byte-level codecs of `format.hpp` (section 4) to
`object_store_t` (section 2.3) without issuing any direct POSIX calls
(`poc/CHARTER.md:134-137`). Upper layers (M1 tests and the M2+ storage engine)
read and write lineage packs, radix nodes, commits, branch refs, and pinned
external bases through these typed helpers so receipt checking, SHA-256 content
addressing, per-page CRC-32C checksum verification (for accidental-damage
detection), class byte-size ceilings before allocation, and base-size /
base-digest verification are enforced in one place (`poc/CHARTER.md:67-68,72,192`;
`sections/design.tex:195-203`; `sections/publication.tex:130-140`). Storage
durability is guaranteed by the `object_store_t` backend: alongside durable
write staging and the ref recovery barrier, `local_store_t` calls `fsync_dir`
on the object's kind directory before every successful `get_immutable`,
`get_immutable_range`, or `stat_immutable` returns: one directory sync per
successful call, with no flag and no caching, because another process may link
an object at any time and an earlier sync cannot cover a later `link`. A failed
sync returns `errc_t::io_error`; a missing kind directory returns
`errc_t::corrupt` (section 3.3).

### 5.1 No-bytes-on-error and no-fallback rule

Across every operation in `store_io.hpp`:

1. **No bytes returned on error:** Value-returning readers (`read_pack`,
   `read_node`, `read_commit`, `read_ref`) return `std::unexpected(error_t{...})`
   containing no payload object whenever any lookup, length, checksum, digest,
   or invariant check fails. Span-taking ranged readers (`read_pack_page`,
   `read_base_range`) read store data into internal scratch storage and copy
   into the caller's `out` span **only after** every required integrity check
   passes; on any error, `out` is left completely unmodified.
2. **No fallback:** A missing (`errc_t::not_found`), truncated or out-of-bounds
   (`errc_t::short_object`), or corrupted (`errc_t::corrupt`) pack, node,
   commit, ref, or base object is always a fatal error for that operation. No
   function in `store_io` (and no caller in M2+) may substitute zero bytes,
   stale bytes, or base-object bytes when a read or check fails
   (`poc/CHARTER.md:67,192`; `sections/design.tex:195-203,237-239`;
   `sections/evaluation.tex:55-57`).
3. **Backend errors pass through unchanged:** Typed operations propagate
   backend errors unchanged. The backend reports a missing required layout
   directory as `errc_t::corrupt` and a missing key as `errc_t::not_found`; the
   typed layer passes both through without remapping them.

### 5.2 Public C++23 interface (`include/objstore/store_io.hpp`)

```cpp
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "objstore/object_store.hpp"

namespace objstore {

// Returned by write_pack, write_node, and write_commit after put_immutable
// succeeds and the returned receipt passes (key, size, sha256) verification.
struct write_object_result_t {
    sha256_t      id      = {}; // 32-byte binary SHA-256 of the encoded object bytes
    std::string   id_hex;       // 64-char lowercase hex store key (format_hex64(id))
    put_receipt_t receipt = {}; // Verified backend receipt
};

// Whole-pack payload returned by read_pack (verified header + N * S contiguous
// page payload bytes; trailing CRC-32C table already verified and stripped).
struct pack_object_t {
    pack_header_t          header = {};
    std::vector<std::byte> pages; // Exactly header.page_count * (1ULL << header.page_log2) bytes
};

// Optional per-session cache of decoded immutable pack headers for
// read_pack_page (section 4.1). Stores only the decoded pack_header_t (saving
// the 64-byte header range read); stored pack size is still checked via
// stat_immutable on every call. Not synchronized internally; share across
// threads only with external locking.
struct pack_header_cache_t {
    std::unordered_map<std::string, pack_header_t> by_pack_id;
};

// Decoded branch ref head paired with its opaque store conditional token E.
struct loaded_ref_t {
    ref_head_t  head          = {}; // Decoded (C, g, i) from 80-byte ref payload
    std::string version_token;      // Non-empty opaque conditional token E from get_ref
};

// Outcome of create_ref or advance_ref, mirroring put_ref_result_t while also
// returning the exact (C, g, i) head serialized for the attempt (used by M5
// intent persistence and reconciliation).
struct write_ref_result_t {
    cas_outcome_t outcome        = cas_outcome_t::failed_pre_cas;
    errc_t        err            = errc_t::io_error;
    ref_head_t    attempted_head = {}; // Exact (C, g, i) minted and encoded before put_ref
    std::string   version_token;       // Populated iff outcome == cas_outcome_t::ok
    std::string   message;
};

// Controls optional full-object SHA-256 verification on external base reads.
// Trusted zero-copy (`off`) is the default (`poc/CHARTER.md:67`; `sections/design.tex:198-203`).
enum class base_verify_t : std::uint8_t {
    off = 0, // Enforce stat_external size == binding.size on every call; skip SHA-256
    on  = 1  // Enforce size on every call + verify full-object SHA-256 when binding.sha256 is set
};

// Per-open state caching a passing full-object base SHA-256 check across ranged
// reads ONLY when the backend guarantees an immutable external snapshot
// (store.capabilities().supports_external_versions && !binding.version.empty()).
// Ignored (neither consulted nor updated) on backends without immutable
// snapshots, such as local_store_t.
struct base_verify_state_t {
    bool          digest_verified = false;
    std::string   key;
    std::string   version; // Non-empty immutable snapshot version when digest_verified == true
    std::uint64_t size   = 0;
    sha256_t      sha256 = {};
};

// --- Immutable native packs ---

result_t<write_object_result_t> write_pack(object_store_t            &store,
                                           std::uint8_t               page_log2,
                                           std::span<const std::byte> contiguous_pages);

result_t<pack_object_t>         read_pack(object_store_t  &store,
                                          std::string_view pack_id_hex);

result_t<void>                  read_pack_page(object_store_t      &store,
                                               std::string_view     pack_id_hex,
                                               std::uint64_t        byte_offset,
                                               std::size_t          page_size,
                                               std::span<std::byte> out,
                                               pack_header_cache_t *hdr_cache = nullptr);

// --- Immutable radix nodes ---

result_t<write_object_result_t> write_node(object_store_t &store,
                                           const node_t   &node);

result_t<node_t>                read_node(object_store_t  &store,
                                          std::string_view node_id_hex);

// --- Immutable commit descriptors ---

result_t<write_object_result_t> write_commit(object_store_t &store,
                                             const commit_t &commit);

result_t<commit_t>              read_commit(object_store_t  &store,
                                            std::string_view commit_id_hex);

// --- Conditional branch refs ---

result_t<loaded_ref_t>          read_ref(object_store_t  &store,
                                         std::string_view branch);

// Wraps encode_ref + put_ref(..., if_none_match_star_t{}). Mints fresh non-zero
// generation g and fresh non-zero incarnation i (`sections/publication.tex:19-21,136-140`).
write_ref_result_t              create_ref(object_store_t  &store,
                                           std::string_view branch,
                                           const sha256_t  &tip_commit_id);

// Wraps encode_ref + put_ref(..., if_match_t{prior.version_token}). Preserves
// prior.head.incarnation unchanged and mints a fresh non-zero generation g !=
// prior.head.generation (`sections/publication.tex:19-21,136-140`).
write_ref_result_t              advance_ref(object_store_t     &store,
                                            std::string_view    branch,
                                            const loaded_ref_t &prior,
                                            const sha256_t     &new_tip_commit_id);

// --- Pinned external base objects ---

result_t<void>                  read_base_range(object_store_t              &store,
                                                const commit_base_binding_t &binding,
                                                std::uint64_t                offset,
                                                std::span<std::byte>         out,
                                                base_verify_t                verify       = base_verify_t::off,
                                                base_verify_state_t         *verify_state = nullptr);

} // namespace objstore
```

### 5.3 Behavioral semantics

1. **Content-addressed writers and receipt verification (`write_pack`, `write_node`, `write_commit`):**
   - Serialize the input structure with `encode_pack`, `encode_node`, or
     `encode_commit` (returning `errc_t::invalid_argument` on invalid caller
     fields before touching `store`).
   - Compute `digest = sha256(encoded)` (returning `errc_t::io_error` if OpenSSL
     hashing fails), set `id = *digest`, and format `id_hex = format_hex64(id)`.
   - Call `store.put_immutable(kind, id_hex, encoded)`, propagating any backend
     error (`conflict`, `io_error`, `corrupt` for a missing layout directory,
     etc.).
   - Verify the returned `put_receipt_t` against what was sent
     (`sections/publication.tex:130-135`):
     1. `receipt.key == std::string(kind_prefix(kind)) + "/" + id_hex`
     2. `receipt.size == encoded.size()`
     3. `receipt.sha256 == id`
     If any of these three comparisons fails, return `errc_t::corrupt` (so M5
     injected receipt faults are caught deterministically before publication).

2. **Whole-object native readers (`read_pack`, `read_node`, `read_commit`):**
   - Parse `expected_id = parse_hex64(*_id_hex)` (`errc_t::invalid_argument` if
     not 64 lowercase hex characters).
   - Fetch the entire object bounded by its class byte-size ceiling via
     `store.get_immutable(kind, *_id_hex, max_size)` with
     `max_size = k_max_pack_bytes` (`301,989,952`) for `read_pack`,
     `k_max_node_bytes` (`12,320`) for `read_node`, and `k_max_commit_bytes`
     (`9,659` = `176 + 9,479 + 4`) for `read_commit`, where the effective
     pre-allocation limit is `min(max_size, class_max(kind))`
     (`errc_t::not_found` if missing; `errc_t::corrupt` before allocation if
     the stored size exceeds `min(max_size, class_max(kind))`;
     `errc_t::short_object` on concurrent truncation during the backend read;
     `errc_t::io_error` on OS/transport failure).
   - Apply the fixed-header truncation check (`short_object`), fixed-header
     magic/CRC-32C checksum/bounds verification (`corrupt`), and
     checksum-verified total-length comparison (`actual < expected` $\rightarrow$
     `short_object`; `actual > expected` $\rightarrow$ `corrupt`) **before**
     hashing the body, preserving the section 1.3 decision 5 invariant that
     truncated objects never misclassify as hash mismatches.
   - Compute `digest = sha256(bytes)` (propagating `errc_t::io_error` if OpenSSL
     hashing fails) and verify `*digest == expected_id` (`errc_t::corrupt` on
     mismatch).
   - Verify all payload CRC-32C checksums and structural invariants (per-page
     CRC-32C on `read_pack`; level-kind slot rules, zero padding, and non-zero
     `object_id` digests for `child`/`page` slots on `read_node`; trailing
     `commit_crc32c`, non-zero `op_id`, non-zero `parent_id`/`root_node_id`/`base_digest`
     digests when present and all-zero when absent, and cursor-bounded variable
     string rules on `read_commit`).

3. **Single-page pack reader (`read_pack_page`):**
   - Whole-object SHA-256 is **not** checked on `read_pack_page`
     (`sections/design.tex:195-197`; section 4.1): reading an entire
     multi-megabyte pack to check one 4 KiB page would defeat ranged access.
   - Checks execute in the identical 9-step order specified in section 4.1 and
     the section 5.4 table:
     1. **Argument checks:** Validate `validate_object_id(pack_id_hex)`, verify
        that `page_size` is a power of two in `[32, 65536]`, and require
        `out.size() == page_size` (`errc_t::invalid_argument`).
     2. **Header (read or cached):** If `hdr_cache != nullptr` and
        `hdr_cache->by_pack_id.find(std::string{pack_id_hex}) != hdr_cache->by_pack_id.end()`,
        use the cached decoded `pack_header_t hdr`. Otherwise read bytes
        `[0, 64)` via
        `store.get_immutable_range(immutable_kind_t::pack, pack_id_hex, 0, hdr64)`
        (`errc_t::not_found` if missing; `errc_t::short_object` if `< 64` bytes;
        `errc_t::io_error` on I/O error; `errc_t::corrupt` if a required layout
        directory is missing).
     3. **Header decode:** On a `hdr_cache` miss, decode and verify
        `hdr = decode_pack_header(hdr64)` (`errc_t::corrupt` on bad magic,
        `header_crc32c` checksum, version, reserved bytes, `page_log2`, or
        `page_count`), and if `hdr_cache != nullptr`, store `hdr` in
        `hdr_cache->by_pack_id[std::string{pack_id_hex}]`.
     4. **Stored size against expected size (every call, including cache hits):**
        Query `meta = store.stat_immutable(immutable_kind_t::pack, pack_id_hex)`
        (`errc_t::not_found` / `errc_t::io_error` / `errc_t::corrupt` for a
        missing layout directory) and compare `meta.size` against
        `expected_size = 64 + uint64_t(hdr.page_count) * ((1ULL << hdr.page_log2) + 4)`:
        `meta.size < expected_size` $\rightarrow$ `errc_t::short_object`;
        `meta.size > expected_size` $\rightarrow$ `errc_t::corrupt`.
     5. **Page size match:** Check `(1ULL << hdr.page_log2) == page_size`
        (`errc_t::corrupt` if the pack header disagrees with `page_size`).
     6. **Offset alignment and index:** Check `byte_offset >= 64`,
        `(byte_offset - 64) % page_size == 0`, and
        `k = (byte_offset - 64) / page_size < hdr.page_count` (`errc_t::corrupt`
        on misaligned or out-of-range slot offset).
     7. **Payload and CRC range reads:** Read payload
        `[byte_offset, byte_offset + page_size)` into internal buffer `tmp_page`
        and CRC entry `[64 + uint64_t(hdr.page_count) * page_size + 4 * k, +4)`
        into `crc_buf` via `store.get_immutable_range` (`errc_t::not_found` /
        `errc_t::short_object` / `errc_t::io_error` / `errc_t::corrupt` for a
        missing layout directory).
     8. **CRC check:** Verify `crc32c(tmp_page)` equals the little-endian
        `uint32_t` in `crc_buf` (`errc_t::corrupt` on mismatch).
     9. **Copy to `out`:** Copy `tmp_page` into `out` only after step 8 succeeds.

4. **Typed branch ref operations (`read_ref`, `create_ref`, `advance_ref`):**
   - `read_ref`: validates `branch` (`errc_t::invalid_argument`), calls
     `store.get_ref(branch)` (`errc_t::not_found` if absent; `errc_t::corrupt`
     before allocation if the stored ref body exceeds `k_max_ref_bytes = 80` B;
     `errc_t::short_object` on concurrent truncation during the backend read;
     `errc_t::corrupt` if backend `.meta` or token-binding metadata is corrupt,
     including an in-place ref body mutation that mismatches
     `.meta/tokens/<branch>`; `errc_t::io_error` on I/O or OpenSSL failure),
     requires `!raw.version_token.empty()` (`errc_t::corrupt`), decodes
     `decode_ref(raw.body)` (treating a short stored body `< 80` B, such as one
     written through raw `put_ref`, as `errc_t::short_object`, and treating a
     stored body `> 80` B or bad magic/version/reserved/CRC-32C checksum/zero
     `generation` or `incarnation` as `errc_t::corrupt`), and returns
     `loaded_ref_t{head, raw.version_token}`.
   - `create_ref`: validates `branch` (`{failed_pre_cas, invalid_argument, ...}`),
     mints `g = mint_id128()` and `i = mint_id128()` (`{failed_pre_cas, io_error, ...}`
     on CSPRNG failure), encodes `head = {tip_commit_id, *g, *i}` via
     `encode_ref`, calls `store.put_ref(branch, bytes, if_none_match_star_t{})`,
     and returns `write_ref_result_t` with `attempted_head = head`.
   - `advance_ref`: validates `branch`, `!is_all_zero(prior.head.incarnation)`,
     and `!prior.version_token.empty()` (`{failed_pre_cas, invalid_argument, ...}`),
     mints fresh `g = mint_id128()` (re-drawing if `*g == prior.head.generation`
     so $g_{\text{new}} \ne g_{\text{old}}$ holds unconditionally), sets
     `head = {new_tip_commit_id, *g, prior.head.incarnation}`, encodes via
     `encode_ref`, calls `store.put_ref(branch, bytes, if_match_t{prior.version_token})`,
     and returns `write_ref_result_t` with `attempted_head = head`.

5. **External base range reader and optional digest check (`read_base_range`):**
   - **Argument and bound-size checks on every call:** Whether `verify` is `off`
     or `on` (and even when an immutable-snapshot digest pass is cached in
     `verify_state`), every call:
     1. Validates `validate_external_key(binding.key)` (`errc_t::invalid_argument`),
        requires `!binding.sha256.has_value() || !is_all_zero(*binding.sha256)`
        (`errc_t::invalid_argument` if a recorded base digest is all-zero), and
        checks that `offset + out.size()` does not overflow `uint64_t`
        (`errc_t::invalid_argument`).
     2. Calls `meta = store.stat_external({binding.key, binding.version})`
        (`errc_t::unsupported` if `!binding.version.empty()` on local disk;
        `errc_t::not_found` if absent; `errc_t::io_error` on OS/non-regular-file
        error) and compares `meta.size` against `binding.size`:
        - `meta.size < binding.size` $\rightarrow$ `errc_t::short_object`
        - `meta.size > binding.size` $\rightarrow$ `errc_t::corrupt`
     3. Checks `offset <= binding.size && out.size() <= binding.size - offset`
        (`errc_t::short_object` if the requested slice exceeds `binding.size`).
   - **Immutable-snapshot condition for `verify_state` reuse:** Let
     `immutable_snapshot = store.capabilities().supports_external_versions && !binding.version.empty()`.
     A prior SHA-256 pass in `verify_state` may be reused (and recorded) **only**
     when `immutable_snapshot` is `true`. On backends without immutable external
     snapshots (including `local_store_t`, where `supports_external_versions` is
     `false`, or whenever `binding.version.empty()`), `verify_state` is ignored
     completely—neither consulted nor modified—because the underlying external
     object can mutate between calls.
   - **When full-object SHA-256 verification runs (`verify == base_verify_t::on` and `binding.sha256.has_value()`):**
     - **Cached immutable-snapshot hit:** If `immutable_snapshot && verify_state != nullptr && verify_state->digest_verified`
       and `(verify_state->key, verify_state->version, verify_state->size, verify_state->sha256)`
       equals `(binding.key, binding.version, binding.size, *binding.sha256)`,
       skip the full-object stream, read `[offset, offset + out.size())` into
       internal buffer `tmp` via
       `store.get_external_range({binding.key, binding.version}, offset, tmp)`
       (`not_found` / `short_object` / `io_error`), and copy `tmp` into `out`.
     - **Single-stream hash-and-capture pass (every verified read on backends without immutable snapshots, and cold reads on immutable snapshots):**
       Stream `[0, binding.size)` in one pass through
       `store.get_external_range({binding.key, binding.version}, pos, chunk)` in
       fixed chunks of up to `256 KiB` (`262,144` B), feeding every chunk into an
       incremental OpenSSL `EVP_MD_CTX` (`EVP_sha256()`) while simultaneously
       copying the bytes overlapping `[offset, offset + out.size())` from that
       same stream into an internal buffer `captured` of size `out.size()`
       ($O(1)$ working memory beyond the requested `out.size()` slice):
       - Any `get_external_range` failure (`short_object` on concurrent
         truncation, `not_found`, `io_error`) or OpenSSL `EVP_MD_CTX` /
         `EVP_DigestInit_ex` / `EVP_DigestUpdate` / `EVP_DigestFinal_ex` failure
         (`errc_t::io_error`) aborts immediately without modifying `out`.
       - If the finalized digest `computed != *binding.sha256`, leave `out`
         unmodified (if `immutable_snapshot && verify_state != nullptr`, ensure
         `verify_state->digest_verified = false`) and return `errc_t::corrupt`.
       - Only when `computed == *binding.sha256`: if
         `immutable_snapshot && verify_state != nullptr`, record
         `digest_verified = true` and `(binding.key, binding.version, binding.size, *binding.sha256)`
         in `*verify_state`; then copy `captured`—the exact bytes hashed in the
         stream—into `out`.
   - **Unverified range read (`verify == base_verify_t::off`, or `verify == base_verify_t::on && !binding.sha256.has_value()`):**
     After the `stat_external` `meta.size == binding.size` and range-bounds
     checks succeed, skip the SHA-256 stream (`sections/publication.tex:264-265`:
     *"Recorded checksums let the reader detect corruption where available"*),
     read `[offset, offset + out.size())` via `store.get_external_range` into
     internal scratch buffer `tmp` (`not_found` / `short_object` / `io_error`),
     and copy `tmp` into `out`.

### 5.4 Ordered check and error table by operation

Checks for each operation execute strictly top-to-bottom; the first failing
condition aborts the operation and returns no payload bytes.

| Operation | Ordered checks (1 -> N) | Error / outcome raised on failure |
| --- | --- | --- |
| `write_pack` | 1. `encode_pack(page_log2, contiguous_pages)` (`5 <= page_log2 <= 16`, non-empty, multiple of $S$, `<= 256 MiB`)<br>2. `digest = sha256(bytes)` (`id = *digest`, `id_hex = format_hex64(id)`)<br>3. `store.put_immutable(pack, id_hex, bytes)`<br>4. Receipt check: `key == "packs/" + id_hex`, `size == bytes.size()`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::io_error`<br>3. `errc_t::conflict` / `errc_t::io_error` / `errc_t::corrupt` (missing layout directory)<br>4. `errc_t::corrupt` |
| `read_pack` | 1. `parse_hex64(pack_id_hex)`<br>2. `store.get_immutable(pack, pack_id_hex, k_max_pack_bytes)` (effective limit `min(max_size, class_max(pack)) = 301,989,952` B before allocation; concurrent truncation during read)<br>3. Fixed-header availability: `bytes.size() >= 64`<br>4. `decode_pack_header(bytes[0..63])` (magic, `header_crc32c` checksum, version, `page_log2`, reserved, `page_count`)<br>5. Checksum-verified total size `expected = 64 + N * (S + 4)`:<br>   - `bytes.size() < expected`<br>   - `bytes.size() > expected`<br>6. Whole-object digest `digest = sha256(bytes)` and `*digest == expected_id`:<br>   - `sha256(bytes)` fails<br>   - `*digest != expected_id`<br>7. All $N$ trailing `uint32_t` CRC-32C checksums match `crc32c(page_k)` | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::short_object` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6a. `errc_t::io_error`<br>6b. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `read_pack_page` | 1. Argument checks: `validate_object_id(pack_id_hex)`, `page_size` power of two in `[32, 65536]`, `out.size() == page_size`<br>2. Header (read or cached): on `hdr_cache` hit (`by_pack_id.find(std::string{pack_id_hex})`) use cached `pack_header_t`; on miss `get_immutable_range(pack, id, 0, hdr64)`:<br>   - missing key, I/O error, or missing layout directory<br>   - `< 64` bytes<br>3. Header decode *(on `hdr_cache` miss)*: `decode_pack_header(hdr64)` and cache decoded `hdr` at `by_pack_id[std::string{pack_id_hex}]`<br>4. Stored size against expected size *(every call, including `hdr_cache` hits)*: `stat_immutable(pack, id)` vs `expected = 64 + N * (S + 4)`:<br>   - missing key, I/O error, or missing layout directory<br>   - `meta.size < expected`<br>   - `meta.size > expected`<br>5. Page size match: `(1ULL << hdr.page_log2) == page_size`<br>6. Offset alignment and index: `byte_offset >= 64`, `(byte_offset - 64) % page_size == 0`, `k = (byte_offset - 64) / page_size < hdr.page_count`<br>7. Payload and CRC range reads: `get_immutable_range` for payload `[byte_offset, +S)` and CRC `[64 + N*S + 4*k, +4)`<br>8. CRC check: `crc32c(tmp_page) == expected_page_crc` *(whole-pack SHA-256 not checked)*<br>9. Copy `tmp_page` to `out` | 1. `errc_t::invalid_argument`<br>2a. `errc_t::not_found` / `errc_t::io_error` / `errc_t::corrupt` (missing layout directory)<br>2b. `errc_t::short_object`<br>3. `errc_t::corrupt`<br>4a. `errc_t::not_found` / `errc_t::io_error` / `errc_t::corrupt` (missing layout directory)<br>4b. `errc_t::short_object`<br>4c. `errc_t::corrupt`<br>5. `errc_t::corrupt`<br>6. `errc_t::corrupt`<br>7. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error` / `errc_t::corrupt` (missing layout directory)<br>8. `errc_t::corrupt`<br>9. *(succeeds)* |
| `write_node` | 1. `encode_node(node)` (`level <= 7`, `fanout == 256`, slot rules, `>= 1` non-empty slot)<br>2. `digest = sha256(bytes)` (`id = *digest`, `id_hex = format_hex64(id)`)<br>3. `store.put_immutable(node, id_hex, bytes)`<br>4. Receipt check: `key == "nodes/" + id_hex`, `size == 12320`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::io_error`<br>3. `errc_t::conflict` / `errc_t::io_error` / `errc_t::corrupt` (missing layout directory)<br>4. `errc_t::corrupt` |
| `read_node` | 1. `parse_hex64(node_id_hex)`<br>2. `store.get_immutable(node, node_id_hex, k_max_node_bytes)` (effective limit `min(max_size, class_max(node)) = 12,320` B before allocation; concurrent truncation during read)<br>3. Fixed-header availability: `bytes.size() >= 32`<br>4. Fixed-header magic, `header_crc32c` checksum, `version == 1`, `level <= 7`, `slot_encoding == 1`, `fanout == 256`, `reserved == 0^14`<br>5. Checksum-verified total size (`12320` B):<br>   - `bytes.size() < 12320`<br>   - `bytes.size() > 12320`<br>6. Whole-object digest `digest = sha256(bytes)` and `*digest == expected_id`:<br>   - `sha256(bytes)` fails<br>   - `*digest != expected_id`<br>7. Per-slot rules (level-kind separation, `extent` rejected, `non_empty >= 1`, zero padding, non-zero `object_id` for `child`/`page`, aligned `byte_offset`) | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::short_object` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6a. `errc_t::io_error`<br>6b. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `write_commit` | 1. `encode_commit(commit)` (geometry, flags, base/root invariants, string validators)<br>2. `digest = sha256(bytes)` (`id = *digest`, `id_hex = format_hex64(id)`)<br>3. `store.put_immutable(commit, id_hex, bytes)`<br>4. Receipt check: `key == "commits/" + id_hex`, `size == bytes.size()`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::io_error`<br>3. `errc_t::conflict` / `errc_t::io_error` / `errc_t::corrupt` (missing layout directory)<br>4. `errc_t::corrupt` |
| `read_commit` | 1. `parse_hex64(commit_id_hex)`<br>2. `store.get_immutable(commit, commit_id_hex, k_max_commit_bytes)` (effective limit `min(max_size, class_max(commit)) = 9,659` B before allocation; concurrent truncation during read)<br>3. Fixed-header availability: `bytes.size() >= 176`<br>4. Fixed-header magic, `header_crc32c` checksum, `version == 1`, `page_log2`, `height`, `flags`, `reserved`, `external_pack_count == 0`, `var_section_bytes in [9, 9479]`<br>5. Checksum-verified total size `expected = 180 + var_section_bytes`:<br>   - `bytes.size() < expected`<br>   - `bytes.size() > expected`<br>6. Whole-object digest `digest = sha256(bytes)` and `*digest == expected_id`:<br>   - `sha256(bytes)` fails<br>   - `*digest != expected_id`<br>7. Trailing `commit_crc32c` checksum, parent/op, empty-map/root, base/`base_limit`, and cursor-bounded variable-string framing/UTF-8/validator invariants | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::short_object` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6a. `errc_t::io_error`<br>6b. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `read_ref` | 1. `validate_branch_name(branch)`<br>2. `store.get_ref(branch)` (stored body `> 80` B rejected before allocation; concurrent truncation during read; `.meta` / token-metadata check)<br>3. `!raw.version_token.empty()`<br>4. Short ref body (e.g., `< 80` B written via raw `put_ref`): `raw.body.size() < 80`<br>5. Excess bytes (`> 80`), magic `"H5OSREF1"`, `version == 1`, reserved zero, `crc32c` checksum, non-zero `g` and `i` | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::short_object` / `errc_t::io_error`<br>3. `errc_t::corrupt`<br>4. `errc_t::short_object`<br>5. `errc_t::corrupt` |
| `create_ref` | 1. `validate_branch_name(branch)`<br>2. `mint_id128()` for `g` and `i`, `encode_ref({tip_commit_id, g, i})`<br>3. `store.put_ref(branch, bytes, if_none_match_star_t{})` | 1. `{failed_pre_cas, errc_t::invalid_argument}`<br>2. `{failed_pre_cas, errc_t::io_error}`<br>3. `{ok, ok}` / `{lost, precondition_failed}` / `{failed_pre_cas, ...}` / `{unknown, uncertain}` |
| `advance_ref` | 1. `validate_branch_name(branch)`, `!is_all_zero(prior.head.incarnation)`, `!prior.version_token.empty()`<br>2. `mint_id128()` (`g != prior.head.generation`), `encode_ref({new_tip_commit_id, g, prior.head.incarnation})`<br>3. `store.put_ref(branch, bytes, if_match_t{prior.version_token})` | 1. `{failed_pre_cas, errc_t::invalid_argument}`<br>2. `{failed_pre_cas, errc_t::io_error}`<br>3. `{ok, ok}` / `{lost, precondition_failed}` / `{failed_pre_cas, ...}` / `{unknown, uncertain}` |
| `read_base_range` | 1. `validate_external_key(binding.key)`, `!binding.sha256 \|\| !is_all_zero(*binding.sha256)`, `offset + out.size()` no overflow<br>2. `store.stat_external({binding.key, binding.version})` *(runs on every call)*:<br>   - non-empty `version` on unversioned store<br>   - missing base object<br>   - I/O or non-regular file<br>3. Bound-size equality *(runs on every call)*:<br>   - `meta.size < binding.size`<br>   - `meta.size > binding.size`<br>4. Requested slice bounds: `offset <= binding.size && out.size() <= binding.size - offset`<br>5. *(If `verify == on && binding.sha256.has_value()` and not cached in `verify_state` under `supports_external_versions && !binding.version.empty()`)* Single-stream `[0, binding.size)` via `get_external_range` into OpenSSL `EVP_sha256()` while capturing `[offset, offset + out.size())`; on match record `verify_state` *(only for immutable snapshots)* and copy captured bytes to `out`<br>6. *(Otherwise: `verify == off`, no recorded digest, or immutable-snapshot `verify_state` cache hit)* `store.get_external_range({binding.key, binding.version}, offset, tmp)` $\rightarrow$ copy `tmp` to `out` | 1. `errc_t::invalid_argument`<br>2a. `errc_t::unsupported`<br>2b. `errc_t::not_found`<br>2c. `errc_t::io_error`<br>3a. `errc_t::short_object`<br>3b. `errc_t::corrupt`<br>4. `errc_t::short_object`<br>5. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error` / `errc_t::corrupt`<br>6. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error` |

---

---

## 6. Source layout and CMake changes

### 6.1 Directory tree under `objstore/`

All M0 probe sources remain at their existing paths without edits. Every new M1
header, implementation unit, test, and document is isolated under `include/objstore/`,
`src/store/`, `tests/store/`, and `docs/` (`poc/CHARTER.md:126-129,170-174`):

```text
objstore/
  CMakeLists.txt                              # Updated: always builds objstore_store + M1 tests;
                                              # gates objstore_probe + M0 tests on OBJSTORE_WITH_HDF5
  README.md                                   # Existing reproducibility record (unchanged in M1)
  docs/
    store-format.md                           # NEW: this document
  include/
    objstore_probe.h                          # Existing M0 C probe header (unchanged)
    objstore/
      error.hpp                               # NEW: errc_t, cas_outcome_t, error_t, result_t (section 2.1)
      hash.hpp                                # NEW: sha256_t, id128_t, sha256, crc32c, hex, mint_id128 (section 2.2)
      object_store.hpp                        # NEW: object_store_t, receipts, ref conditions, validators (section 2.3)
      format.hpp                              # NEW: pack/node/commit/ref structs, size ceilings & pure codecs (section 4)
      local_store.hpp                         # NEW: local_store_config_t, local_store_t (section 3.1)
      test_hooks.hpp                          # NEW (hooks ON only): objstore::test_hooks callbacks, fsync_dir counters, lock events
      store_io.hpp                            # NEW: typed store readers/writers & integrity checks (section 5)
  src/
    probe_core.hpp                            # Existing M0 probe internals (unchanged)
    probe_core.cpp                            # Existing M0 probe internals (unchanged)
    probe_vfd.cpp                             # Existing M0 probe VFD (unchanged)
    store/
      error.cpp                               # NEW: to_string(errc_t), to_string(cas_outcome_t)
      hash.cpp                                # NEW: OpenSSL EVP SHA-256, RAND_bytes, table-driven CRC-32C, hex
      object_store.cpp                        # NEW: kind_prefix, validate_object_id/branch_name/external_key
      format.cpp                              # NEW: encode/decode for pack headers, packs, nodes, commits, refs
      local_store.cpp                         # NEW: POSIX directory backend, staging, fsync, flock, .meta/tokens
      store_io.cpp                            # NEW: typed object/ref/base I/O, receipt & integrity checks
      test_hooks.cpp                          # NEW (hooks ON only): test hook state, compiled into objstore_store only with hooks ON
  tests/
    common.hpp                                # Existing M0 HDF5 probe test helpers (unchanged)
    test_bounds.cpp                           # Existing M0 test (unchanged)
    test_close_degree.cpp                     # Existing M0 test (unchanged)
    test_cmp_binding.cpp                      # Existing M0 test (unchanged)
    test_eof_eoa.cpp                          # Existing M0 test (unchanged)
    test_fapl_counts.cpp                      # Existing M0 test (unchanged)
    test_lifecycle.cpp                        # Existing M0 test (unchanged)
    test_mem_types.cpp                        # Existing M0 test (unchanged)
    test_reuse.cpp                            # Existing M0 test (unchanged)
    test_semi_close_release.cpp               # Existing M0 test (unchanged)
    test_sticky_errors.cpp                    # Existing M0 test (unchanged)
    store/
      store_test_common.hpp                   # NEW: HDF5-free throwing CHECK macro & RAII scratch_dir_t helper
      test_store_hash.cpp                     # NEW: CTest store_hash
      test_store_codec_pack.cpp               # NEW: CTest store_codec_pack
      test_store_codec_node.cpp               # NEW: CTest store_codec_node
      test_store_codec_commit.cpp             # NEW: CTest store_codec_commit
      test_store_codec_ref.cpp                # NEW: CTest store_codec_ref
      test_store_local_immutable.cpp          # NEW: CTest store_local_immutable
      test_store_local_refs.cpp               # NEW: CTest store_local_refs (raw get_ref/put_ref on local_store_t)
      test_store_ref_cas.cpp                  # NEW: CTest store_ref_cas (typed store_io create_ref/advance_ref/read_ref)
      test_store_token_crash.cpp              # NEW: CTest store_token_crash (.meta/tokens repair & missing token_seq)
      test_store_base.cpp                     # NEW: CTest store_base (external base size & full-stream SHA-256)
      test_store_integrity.cpp                # NEW: CTest store_integrity (fault matrix, ceilings, SHA-256 vs CRC)
      test_store_reopen.cpp                   # NEW: CTest store_reopen (multi-process fork+execv range & CAS reopen)
      test_store_ref_race.cpp                 # NEW: CTest store_ref_race (paused-writer lock probe plus two 8-process CAS stress rounds; hooks ON only)
      test_store_lineage_hooks.cpp            # NEW: CTest store_lineage_hooks (creation interleavings, containment, open and read syncs; hooks ON only)
```

Header completion notes for `include/objstore/`:
- In `include/objstore/format.hpp`, include `k_ref_encoded_size` (`80`),
  `ref_head_t`, `encode_ref`, and `decode_ref` (section 4.4) alongside the
  pack/node/commit declarations of sections 4.1 to 4.3; set
  `inline constexpr std::uint64_t k_default_pack_target = 16ULL << 20;` (`16 MiB`,
  matching `poc/CHARTER.md:159-160`); and expose the per-class byte ceilings
  enforced before allocation (`k_max_pack_bytes = 301'989'952ULL`,
  `k_node_total_bytes_m1 = 12'320`, `k_max_commit_bytes = 9'659`, and
  `k_ref_encoded_size = 80`; sections 2.3, 4, and 5).
- In `include/objstore/store_io.hpp`, `pack_header_cache_t` caches only the
  decoded 64-byte `pack_header_t` per `pack_id` (`read_pack_page` still checks
  stored pack length via `stat_immutable` on every call, including cache hits;
  sections 4.1 and 5.3), and `base_verify_state_t` reuses a prior SHA-256 pass
  only when `store.capabilities().supports_external_versions && !binding.version.empty()`
  (so `local_store_t` ignores `verify_state` and streams the full base object on
  every verified `read_base_range` call; section 5.3).
- `include/objstore/local_store.hpp` exposes `local_store_config_t` (section 3.1)
  and the concrete backend class without leaking POSIX headers (`<sys/file.h>`,
  etc.) into public consumers. Both `lineage_root` and `external_root` are
  required and must resolve to disjoint canonical directories (section 3.5). A
  `local_store_t` instance belongs to one process: its internal `.lock`
  descriptor is opened with `O_CLOEXEC`, and neither parent nor child may use a
  pre-`fork()` `local_store_t` after `fork()` (section 3.1):

```cpp
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/object_store.hpp"

namespace objstore {

struct local_store_config_t {
    std::filesystem::path lineage_root;              // Required: directory for this lineage
    std::filesystem::path external_root;             // Required: disjoint root for external keys (no default)
    bool                  create_if_missing = true;  // Create new lineage layout (with token_seq = 0) if absent
};

// Single-process POSIX directory backend. Do not share or use an instance
// across fork(); each process must call local_store_t::open() after fork/exec.
class local_store_t final : public object_store_t {
public:
    static result_t<std::unique_ptr<local_store_t>> open(const local_store_config_t &cfg);

    ~local_store_t() override;

    local_store_t(const local_store_t &)            = delete;
    local_store_t &operator=(const local_store_t &) = delete;

    store_capabilities_t capabilities() const noexcept override;

    result_t<put_receipt_t>          put_immutable(immutable_kind_t           kind,
                                                   std::string_view           id,
                                                   std::span<const std::byte> data) override;
    result_t<object_meta_t>          stat_immutable(immutable_kind_t kind,
                                                    std::string_view id) override;
    result_t<std::vector<std::byte>> get_immutable(immutable_kind_t kind,
                                                   std::string_view id,
                                                   std::uint64_t    max_size) override;
    result_t<void>                   get_immutable_range(immutable_kind_t     kind,
                                                         std::string_view     id,
                                                         std::uint64_t        offset,
                                                         std::span<std::byte> out) override;

    result_t<object_meta_t>          stat_external(const external_ref_t &ext) override;
    result_t<void>                   get_external_range(const external_ref_t &ext,
                                                        std::uint64_t         offset,
                                                        std::span<std::byte>  out) override;

    result_t<ref_object_t>           get_ref(std::string_view branch) override;
    put_ref_result_t                 put_ref(std::string_view           branch,
                                             std::span<const std::byte> body,
                                             const ref_condition_t     &cond) override;

private:
    struct impl_t;
    explicit local_store_t(std::unique_ptr<impl_t> impl) noexcept;
    std::unique_ptr<impl_t> impl_;
};

} // namespace objstore
```

### 6.2 `objstore/CMakeLists.txt` specification

`objstore_store` links `OpenSSL::Crypto` `PRIVATE` and has zero HDF5 include or
link dependencies. Both `OBJSTORE_STORE_SOURCES` and `OBJSTORE_STORE_TESTS` are
explicit lists edited at each implementation step in section 8 (never populated
with `file(GLOB ...)` or `if(EXISTS ...)` probes), so every intermediate step
registers and compiles only the library units and test executables that exist at
that step.

`OBJSTORE_ENABLE_TEST_HOOKS` defaults to `OFF`. Only when
`-DOBJSTORE_ENABLE_TEST_HOOKS=ON` is set does CMake add the `PRIVATE`
compile-time definition `OBJSTORE_ENABLE_TEST_HOOKS=1` to `objstore_store`,
add `src/store/test_hooks.cpp` to it, and build and register `store_ref_race`
and `store_lineage_hooks` (section 7.2), each also compiled with
`OBJSTORE_ENABLE_TEST_HOOKS=1` (`PRIVATE`). The hooks are the in-process
callbacks, per-target `fsync_dir` counters, the `initial_link_eexist` counter
(initial `link` of `.meta/token_seq` lost with `EEXIST`), one-shot injected
`fsync_dir` failure and `put_ref` lock-event log declared in
`include/objstore/test_hooks.hpp` (sections 3.1 to 3.4); there is no
environment-variable delay. With the default `OFF`, `objstore_store` contains
no hook code, counters or environment reads, and neither test is registered
(12 M1 tests instead of 14).

`OBJSTORE_WITH_HDF5` defaults to `AUTO` in a fresh CMake cache so invocations
supplying `-DCMAKE_PREFIX_PATH=<hdf5-install>` (or `-DHDF5_ROOT=...`)
automatically find HDF5 and build `objstore_probe` plus all 11 M0 tests with
unchanged target and CTest names, while environments without HDF5 (or explicit
`-DOBJSTORE_WITH_HDF5=OFF`) build and test `objstore_store` cleanly. Plain
`enable_testing()` is retained rather than `include(CTest)` because Step 8
invokes Valgrind directly with per-PID `--log-file=.../vg.%p.log` rather than
`ctest -T memcheck` (if `ctest -T memcheck` were kept, `include(CTest)` would be
required to generate `DartConfiguration.tcl`). The listing below shows the
completed final-step state of `objstore/CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.20)
project(objstore_probe LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS OFF)

enable_testing()

# ---------------------------------------------------------------------------
# M1: HDF5-independent local object store and experimental format library
# ---------------------------------------------------------------------------
find_package(OpenSSL REQUIRED)

option(OBJSTORE_ENABLE_TEST_HOOKS
  "Enable test-only hooks in local_store_t and register store_ref_race and store_lineage_hooks" OFF)

# Grown step by step in section 8 (Step 1 starts with src/store/error.cpp only).
set(OBJSTORE_STORE_SOURCES
  src/store/error.cpp
  src/store/hash.cpp
  src/store/object_store.cpp
  src/store/format.cpp
  src/store/local_store.cpp
  src/store/store_io.cpp
)

add_library(objstore_store STATIC ${OBJSTORE_STORE_SOURCES})
target_include_directories(objstore_store PUBLIC include PRIVATE src)
target_link_libraries(objstore_store PRIVATE OpenSSL::Crypto)
target_compile_options(objstore_store PRIVATE -Wall -Wextra)
if(OBJSTORE_ENABLE_TEST_HOOKS)
  target_sources(objstore_store PRIVATE src/store/test_hooks.cpp)
  target_compile_definitions(objstore_store PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
endif()

# Grown step by step in section 8 (Step 1 starts with an empty list).
set(OBJSTORE_STORE_TESTS
  store_hash
  store_codec_pack
  store_codec_node
  store_codec_commit
  store_codec_ref
  store_local_immutable
  store_local_refs
  store_ref_cas
  store_token_crash
  store_base
  store_integrity
  store_reopen
)
# Added in Step 7 once tests/store/test_store_ref_race.cpp and
# tests/store/test_store_lineage_hooks.cpp exist.
set(OBJSTORE_HOOK_TESTS)
if(OBJSTORE_ENABLE_TEST_HOOKS)
  set(OBJSTORE_HOOK_TESTS store_ref_race store_lineage_hooks)
  list(APPEND OBJSTORE_STORE_TESTS ${OBJSTORE_HOOK_TESTS})
endif()

foreach(st IN LISTS OBJSTORE_STORE_TESTS)
  add_executable(test_${st} tests/store/test_${st}.cpp)
  target_link_libraries(test_${st} PRIVATE objstore_store)
  target_include_directories(test_${st} PRIVATE tests/store)
  target_compile_definitions(test_${st} PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(test_${st} PRIVATE -Wall -Wextra)
  add_test(NAME ${st} COMMAND test_${st})
endforeach()
foreach(st IN LISTS OBJSTORE_HOOK_TESTS)
  target_compile_definitions(test_${st} PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
endforeach()

# Use an isolated OpenSSL context to exercise provider failures in the hash test.
target_link_libraries(test_store_hash PRIVATE OpenSSL::Crypto)

# ---------------------------------------------------------------------------
# M0: Optional HDF5 VFD probe and 11 probe tests (AUTO | ON | OFF)
# ---------------------------------------------------------------------------
set(OBJSTORE_WITH_HDF5 "AUTO" CACHE STRING "Build HDF5 probe VFD and M0 tests: AUTO, ON, or OFF")
set_property(CACHE OBJSTORE_WITH_HDF5 PROPERTY STRINGS AUTO ON OFF)

if(NOT OBJSTORE_WITH_HDF5 MATCHES "^(AUTO|ON|OFF)$")
  message(FATAL_ERROR "OBJSTORE_WITH_HDF5 must be AUTO, ON, or OFF (got '${OBJSTORE_WITH_HDF5}')")
endif()

set(OBJSTORE_BUILD_PROBE OFF)
if(NOT OBJSTORE_WITH_HDF5 STREQUAL "OFF")
  # Hint with -DCMAKE_PREFIX_PATH=<hdf5 install> or -DHDF5_ROOT=<hdf5 install>.
  if(HDF5_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${HDF5_ROOT}")
  endif()
  if(OBJSTORE_WITH_HDF5 STREQUAL "ON")
    find_package(HDF5 CONFIG REQUIRED COMPONENTS C shared)
    set(OBJSTORE_BUILD_PROBE ON)
  else() # AUTO
    find_package(HDF5 CONFIG QUIET COMPONENTS C shared)
    if(HDF5_FOUND)
      set(OBJSTORE_BUILD_PROBE ON)
    else()
      message(STATUS "HDF5 not found (OBJSTORE_WITH_HDF5=AUTO); skipping objstore_probe and M0 tests")
    endif()
  endif()
endif()

if(OBJSTORE_BUILD_PROBE)
  if(TARGET hdf5::hdf5-shared)
    set(OBJSTORE_HDF5_TARGET hdf5::hdf5-shared)
  elseif(TARGET hdf5-shared)
    set(OBJSTORE_HDF5_TARGET hdf5-shared)
  else()
    message(FATAL_ERROR "no shared HDF5 C target found")
  endif()

  option(OBJSTORE_PROBE_FSYNC "flush callback calls fsync" OFF)
  set(OBJSTORE_PROBE_DEFAULT_FLMAP "DICHOTOMY" CACHE STRING "default fl_map: DICHOTOMY or SINGLE")
  set_property(CACHE OBJSTORE_PROBE_DEFAULT_FLMAP PROPERTY STRINGS DICHOTOMY SINGLE)

  add_library(objstore_probe STATIC src/probe_core.cpp src/probe_vfd.cpp)
  target_include_directories(objstore_probe PUBLIC include PRIVATE src)
  target_link_libraries(objstore_probe PUBLIC ${OBJSTORE_HDF5_TARGET})
  target_compile_options(objstore_probe PRIVATE -Wall -Wextra)
  if(OBJSTORE_PROBE_FSYNC)
    target_compile_definitions(objstore_probe PRIVATE OBJSTORE_PROBE_FSYNC=1)
  endif()
  if(OBJSTORE_PROBE_DEFAULT_FLMAP STREQUAL "SINGLE")
    target_compile_definitions(objstore_probe PRIVATE OBJSTORE_PROBE_DEFAULT_FLMAP=1)
  endif()

  foreach(t lifecycle fapl_counts close_degree cmp_binding mem_types semi_close_release sticky_errors eof_eoa bounds)
    add_executable(test_${t} tests/test_${t}.cpp)
    target_link_libraries(test_${t} PRIVATE objstore_probe)
    target_include_directories(test_${t} PRIVATE tests)
    target_compile_options(test_${t} PRIVATE -Wall -Wextra)
    add_test(NAME ${t} COMMAND test_${t})
  endforeach()

  add_executable(test_reuse tests/test_reuse.cpp)
  target_link_libraries(test_reuse PRIVATE objstore_probe)
  target_include_directories(test_reuse PRIVATE tests)
  target_compile_options(test_reuse PRIVATE -Wall -Wextra)
  add_test(NAME reuse_raw_to_meta COMMAND test_reuse raw_to_meta)
  add_test(NAME reuse_meta_to_raw COMMAND test_reuse meta_to_raw)
endif()
```

### 6.3 Configure, build, and test commands

All build directories live outside the git working tree under `<workspace>/build/hdf5/debug/...`.

1. **HDF5-free M1 store gate configuration (`-DOBJSTORE_WITH_HDF5=OFF -DOBJSTORE_ENABLE_TEST_HOOKS=ON`, 14 M1 tests; 12 M1 tests when `OBJSTORE_ENABLE_TEST_HOOKS=OFF`):**

```sh
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
      -B build/hdf5/debug/object-store-vfd-m1 \
      -DCMAKE_BUILD_TYPE=Debug \
      -DOBJSTORE_WITH_HDF5=OFF \
      -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
  && cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel \
  && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 --no-tests=error --output-on-failure
```

2. **Full M0 + M1 gate configuration with HDF5 (`-DCMAKE_PREFIX_PATH=<hdf5-install> -DOBJSTORE_ENABLE_TEST_HOOKS=ON`, 25 tests = 14 M1 + 11 M0; 23 tests when `OBJSTORE_ENABLE_TEST_HOOKS=OFF`):**

```sh
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
      -B build/hdf5/debug/object-store-vfd-m1-hdf5 \
      -DCMAKE_BUILD_TYPE=Debug \
      -DOBJSTORE_WITH_HDF5=ON \
      -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
      -DCMAKE_PREFIX_PATH=<hdf5-install> \
  && cmake --build build/hdf5/debug/object-store-vfd-m1-hdf5 --parallel \
  && ctest --test-dir build/hdf5/debug/object-store-vfd-m1-hdf5 --no-tests=error --output-on-failure
```

*(Note on `OBJSTORE_WITH_HDF5=AUTO`: the `AUTO` default in
`set(OBJSTORE_WITH_HDF5 "AUTO" CACHE STRING ...)` applies only when configuring
a **fresh** build directory whose `CMakeCache.txt` does not already define
`OBJSTORE_WITH_HDF5`—or when `-DOBJSTORE_WITH_HDF5=AUTO` /
`-UOBJSTORE_WITH_HDF5` is passed explicitly. Re-running `cmake` on an existing
build directory preserves its cached `ON` or `OFF` setting. Configuring a fresh
build directory without `-DOBJSTORE_WITH_HDF5=...` and with
`-DCMAKE_PREFIX_PATH=<hdf5-install> -DOBJSTORE_ENABLE_TEST_HOOKS=ON` exercises
`AUTO` detection and must register and pass all 25 CTest tests—or 23 tests,
omitting `store_ref_race` and `store_lineage_hooks`, when `OBJSTORE_ENABLE_TEST_HOOKS` is left at its
`OFF` default.)*

---

---

## 7. Test plan

### 7.1 Scratch directory, exception-unwinding assertions, and fixture discipline

- **Exception-throwing `CHECK` so RAII cleanup always runs:**
  `tests/store/store_test_common.hpp` defines `objstore_test::failure_t`
  (deriving from `std::runtime_error`) and an HDF5-free `CHECK(cond)` macro that
  prints `file:line: CHECK failed: <expr>` to `stderr` and **throws
  `objstore_test::failure_t`** instead of calling `std::exit(1)`. Every test
  `main` (and every forked child runner in `store_local_refs`,
  `store_ref_race` and `store_lineage_hooks`) executes its test body inside a `try / catch` block
  (`run_test_main(fn)`) that catches `failure_t` and `std::exception` and
  returns exit code `1` only after stack unwinding completes. All local
  `local_store_t` handles, file descriptors, and `scratch_dir_t` instances
  therefore unwind deterministically even when an assertion fails.
- **Disjoint scratch paths (`scratch_dir_t`):**
  `scratch_dir_t` creates a fresh root directory via `mkdtemp(3)` under
  `${TMPDIR:-/tmp}/objstore_m1_<test>_XXXXXX` (falling back to
  `./objstore_m1_<test>_XXXXXX` inside `<workspace>/build/hdf5/debug/...` if
  `$TMPDIR` is unavailable), records its creator PID (`owner_pid_ = getpid()`),
  exposes sibling paths `dir.lineage_root()` (`<root>/lineage`, not pre-created
  when testing first-open or `create_if_missing`) and `dir.external_root()`
  (`<root>/external`, pre-created as a real directory unless testing symlinked
  `external_root` binding) so `lineage_root` and `external_root` have disjoint
  directory identities (section 3.1, section 3.5), and recursively removes its
  `mkdtemp`-minted root in `~scratch_dir_t()` **only** when
  `getpid() == owner_pid_` (so stack unwinding inside a forked child never
  deletes the parent's live scratch directory). No test ever writes inside
  `worktrees/` or `repos/`.
- **Process-local store opens across `fork()` and per-executable process counts
  (section 3.1):**
  No test ever holds an open `local_store_t` across `fork()`. Any parent setup
  store used to seed objects before `fork()` is destroyed before `fork()` is
  called, and every child process opens its own `local_store_t` after `fork()`
  (or after `execv()`). All test pipes and temporary descriptors use
  `O_CLOEXEC` (`pipe2(..., O_CLOEXEC)`). Across the 14 M1 test executables
  (when `OBJSTORE_ENABLE_TEST_HOOKS=ON`), CTest starts **40 processes** in total
  (14 initial test processes plus 26 child processes):
  - **1 process each (10 executables, 10 processes total):** `test_store_hash`,
    `test_store_codec_pack`, `test_store_codec_node`, `test_store_codec_commit`,
    `test_store_codec_ref`, `test_store_local_immutable`, `test_store_ref_cas`,
    `test_store_token_crash`, `test_store_base`, and `test_store_integrity`.
  - **3 processes (`test_store_local_refs`):** 1 parent process plus 2 forked
    child processes in the unpaused concurrent-first-open stress subtest.
  - **4 processes (`test_store_reopen`):** 1 parent process plus 3 sequential
    `fork` + `execv` child processes (`--write`, `--advance`, `--verify`).
  - **18 processes (`test_store_ref_race`, registered only when
    `OBJSTORE_ENABLE_TEST_HOOKS=ON`):** 1 parent process plus 17 forked child
    processes (1 child writer in the deterministic lock-exclusion subtest, 8 in
    the creation stress race, and 8 in the advance stress race).
  - **5 processes (`test_store_lineage_hooks`, registered only when
    `OBJSTORE_ENABLE_TEST_HOOKS=ON`):** 1 parent process plus 2 forked children
    in the paused-link creation case and 2 forked children in the data
    re-check case; its containment, open-sync and read-sync cases run in the
    parent process. When `OBJSTORE_ENABLE_TEST_HOOKS=OFF`, neither
    `store_ref_race` nor `store_lineage_hooks` is registered and the 12
    registered M1 executables run **17 processes** in total.
- **CRC recomputation in codec rejection fixtures:**
  In `store_codec_pack`, `store_codec_node`, `store_codec_commit`, and
  `store_codec_ref`, dedicated checksum tests flip 1 bit without updating CRCs,
  whereas **every** field-bound, version, reserved-byte, flag, slot, and string
  rejection fixture recomputes `header_crc32c` (and trailing `commit_crc32c` or
  ref `crc32c` where present) after mutating the target bytes so decoding passes
  all CRC checks and reaches the intended validation branch.
- **Cold caches, isolated fixtures, and opaque-token discipline:**
  In `store_integrity` and `store_base`, each negative fault case runs against a
  fresh fixture directory (or freshly written untouched object key) with a newly
  constructed, cold `pack_header_cache_t` or `base_verify_state_t` so neither an
  earlier mutation nor an earlier cache entry contaminates subsequent cases.
  Warm-cache and seeded-state checks (`pack_header_cache_t` hits in
  `store_integrity`; pre-seeded `base_verify_state_t` ignored on unversioned
  local bases in `store_base`) run in dedicated, explicitly named subtests. All
  ref tests treat `version_token` as opaque and compare tokens **only** for
  equality or inequality (`==` / `!=`), never lexicographic order (`<` / `>`).
  All waits on child pipes and child exits in `store_local_refs`,
  `store_ref_race` and `store_lineage_hooks` use one monotonic deadline per
  subtest; each process closes the pipe ends it does not use immediately after
  `fork()` (the parent closes its copies of the children's write ends before
  reading); a timeout, EOF before the expected byte, or an abnormal child exit
  fails the test, after which every remaining child is sent `SIGKILL` and
  reaped.
  User-space CTest does **not** simulate kernel or power crashes between
  `link(2)` and `fsync_dir` (unsynced dentry loss requires kernel block-layer
  fault injection such as `dm-flakey`).

### 7.2 CTest matrix

| Test name (CTest) | Executable | Property asserted | Why it fails if the property is false |
| --- | --- | --- | --- |
| `store_hash` | `test_store_hash` | SHA-256 matches NIST FIPS 180-4 vectors (`""` -> `e3b0c442...7852b855`, `"abc"` -> `ba7816bf...15ad`, multi-block 1,000,000 `'a'`); Castagnoli CRC-32C of ASCII `"123456789"` equals `0xE3069283` and `""` equals `0x00000000`; `format_hex64`/`parse_hex64` and `format_hex32`/`parse_hex32` round-trip lowercase hex and reject uppercase `'A'..'F'`, wrong lengths, and non-hex chars with `errc_t::invalid_argument`; `mint_id128()` draws non-zero, distinct 128-bit values; `validate_object_id`, `validate_branch_name` (accepting 1-, 251-, 252-, and **255-byte** branch names; rejecting 0-byte, **256-byte**, leading `.`, `/`, `\\`, and NUL), and `validate_external_key` (rejecting empty, `> 4096` B, leading/trailing `/`, `"//"`, `"."`, `".."`, `\\`, and NUL) enforce exact syntax bounds. | Using IEEE CRC-32 (`0xCBF43926`) instead of Castagnoli CRC-32C fails `0xE3069283`; permissive hex parsing accepts uppercase `'A'..'F'`; capping branch names at 251 bytes (for an obsolete `.tok` suffix) rejects valid 252..255-byte branch names. |
| `store_codec_pack` | `test_store_codec_pack` | `encode_pack` + `decode_pack_header` round-trip for `page_log2 = 5` (`32` B) and `12` (`4096` B); the section 4.1 worked example (`page_log2 = 12`, `page_count = 3`) encodes to **12,364 bytes** (`64` B header + `12,288` B pages at offsets `64`, `4160`, `8256` + `12` B CRC table at `12352..12364`); `< 64` B raises `short_object`; bad magic `"H5OSPAK1"` and raw 1-bit flip (`header_crc32c`) raise `corrupt`; with `header_crc32c` **recomputed** over bytes `0..59`, `version != 1`, non-zero `reserved0`, non-zero byte in `reserved1`, `page_log2` outside `[5,16]`, and `page_count` equal to `0` or `> 2^(28-page_log2)` each independently raise `corrupt`; empty, non-$S$-aligned, or `> 256 MiB` payload input to `encode_pack` raises `invalid_argument`. | Recomputing `header_crc32c` after each header mutation prevents `header_crc32c` from masking a missing `version`, `reserved0`/`reserved1`, `page_log2`, or `page_count` check; checking `header_crc32c` before `< 64` B misclassifies truncation as `corrupt`. |
| `store_codec_node` | `test_store_codec_node` | `encode_node` / `decode_node` round-trip for leaf (`level = 0`, `page` slots) and interior (`level = 1..7`, `child` slots) nodes; the section 4.2 worked example encodes to **12,320 bytes** (`32 + 256 * 48`); `< 32` B and `32..12319` B (with valid 32-B header and valid `header_crc32c`) raise `short_object`; `>= 12321` B (extra byte), bad magic `"H5OSNOD1"`, and raw header 1-bit flip (`header_crc32c`) raise `corrupt`; with `header_crc32c` **recomputed** over bytes `0..27`, `version != 1`, `level > 7`, `slot_encoding != 1`, `fanout != 256`, non-zero header `reserved`, non-zero slot `reserved`, `slot_kind_t::extent` (`kind = 3`), `kind >= 4`, `child` at `level = 0`, `page` at `level >= 1`, `empty` slot with non-zero `object_id`/`byte_offset`, `child`/`page` with all-zero `object_id`, `child` with non-zero `byte_offset`, `page` with `byte_offset < 64` or misaligned `(byte_offset - 64) % 32 != 0` or past max pack payload, and an **all-empty node** (`256` empty slots) each raise `corrupt`. | Recomputing `header_crc32c` forces `decode_node` past the header checksum into each header and slot invariant; omitting M1 gating accepts `extent` (`kind = 3`); failing to require `non_empty_slots >= 1` accepts an all-empty node; `size != 12320 -> corrupt` misclassifies `12319`-byte truncation. |
| `store_codec_commit` | `test_store_codec_commit` | `encode_commit` / `decode_commit` round-trip across root/child, base-free/base-bound, with/without `base_digest`, **255-byte `branch`**, and UTF-8 `provenance`; the section 4.3 worked example encodes to **203 bytes** (`176 + 23 + 4`); `< 176` B and `176..(179 + var_section_bytes)` (truncated variable tail with intact `header_crc32c`) raise `short_object`; extra trailing byte, bad magic `"H5OSCOM1"`, raw header 1-bit flip (`header_crc32c`), and raw variable-string 1-bit flip (`commit_crc32c`) raise `corrupt`; with **both `header_crc32c` and trailing `commit_crc32c` recomputed**, `version != 1`, `page_log2` outside `[5,16]`, `height > 8`, reserved `flags` bits, non-zero `reserved`, `external_pack_count != 0`, `var_section_bytes` outside `[9, 9479]`, all-zero `op_id`, `has_parent` vs `parent_id` mismatch, `(height == 0) != is_all_zero(root_node_id)`, `base_limit > eof`, `base_size < base_limit`, `!has_base` with non-zero `base_limit`/`base_size`/`base_key_len`/`base_version_len`, `has_base_digest` without `has_base` or with zero `base_digest`, invalid `branch`/`base_key`, and truncated/under-consumed string cursors inside `var_section_bytes` each raise `corrupt`. | Recomputing both `header_crc32c` and `commit_crc32c` guarantees every semantic, flag, and variable-string framing check is actually executed rather than short-circuited by a stale CRC; without CRC-checked `var_section_bytes`, mid-string truncation misclassifies as `corrupt` instead of `short_object`. |
| `store_codec_ref` | `test_store_codec_ref` | `encode_ref` / `decode_ref` round-trip; the section 4.4 worked example (`C = 9f86d081...0a08`, `g = 0123456789abcdef0123456789abcdef`, `i = fedcba9876543210fedcba9876543210`) encodes to **80 bytes** with little-endian CRC-32C **`0xe4a3f4ee`** (`ee f4 a3 e4` at bytes `76..79`); `0..79` B raises `short_object`; `>= 81` B (extra byte), bad magic `"H5OSREF1"`, and raw 1-bit flip (`crc32c`) raise `corrupt`; with trailing `crc32c` **recomputed** over bytes `0..75`, `format_version != 1`, non-zero `reserved_flags`/`reserved_pad`, all-zero `generation`, and all-zero `incarnation` each raise `corrupt`; `encode_ref` rejects zero `g` or zero `i` with `invalid_argument`. | Because `decode_ref` checks `crc32c` before `is_all_zero(generation)` and `is_all_zero(incarnation)`, mutating `g` or `i` to zero without recomputing `crc32c` would fail the CRC check and never test the zero-ID rejection path. |
| `store_local_immutable` | `test_store_local_immutable` | (1) `local_store_t::open` rejects empty `external_root` and overlapping `lineage_root`/`external_root` (equal, ancestor, or descendant by `st_dev`/`st_ino`, including through a symlinked `external_root`) with `errc_t::invalid_argument`; (2) **symlinked `external_root` descriptor binding at `open`:** opening with `external_root` set to a symlink `<root>/ext_link -> <root>/ext_real` succeeds and binds the directory descriptor at `open`, so retargeting `<root>/ext_link` afterward to `<lineage_root>` still reads `<root>/ext_real` files and returns `errc_t::not_found` for lineage relative paths (`"refs/main"`, `"packs/<id>"`); (3) `put_immutable`, `stat_immutable`, `get_immutable`, and `get_immutable_range` succeed across `pack`, `node`, and `commit`, each successful read call syncing `<lineage_root>/<kind_dir>` before it returns (the per-call sync count and an injected sync failure are asserted in `store_lineage_hooks`; a kernel/power crash between `link(2)` and `fsync_dir` is not simulated in user-space CTest); (4) first `put_immutable` sets `receipt.created == true` and matching `key`/`size`/`sha256`, re-putting identical bytes returns `created == false`, and re-putting different bytes returns `errc_t::conflict` leaving stored bytes untouched; (5) **`max_size` clamping to `min(max_size, class_max(kind))`:** `get_immutable` rejects stored files larger than a smaller caller `max_size` **and** clamps `max_size` above the class maximum (e.g. `UINT64_MAX`) to `class_max(kind)`, rejecting sparse files of `301,989,953` B (`pack`), `12,321` B (`node`), and `9,660` B (`commit`) with `errc_t::corrupt` before allocation; (6) range read past object end returns `errc_t::short_object`; missing immutable or external key returns `errc_t::not_found`; external leaf symlink (`ELOOP`), intermediate directory symlink (`ELOOP` or `ENOTDIR` under `O_DIRECTORY \| O_NOFOLLOW`), and FIFO (`mkfifo`, `O_NONBLOCK`) all fail with `errc_t::io_error` without blocking; `.tmp/` retains zero files after non-crashed calls. | Resolving `external_root` by path string on each read instead of retaining the directory descriptor opened at `open` lets a post-`open` symlink retarget expose `<lineage_root>` files; omitting `min(max_size, class_max(kind))` lets `max_size = UINT64_MAX` bypass the class ceiling and allocate gigabytes; requiring raw `ELOOP` misses Linux `ENOTDIR` on `O_DIRECTORY \| O_NOFOLLOW` intermediate symlinks; opening a FIFO without `O_NONBLOCK` hangs. |
| `store_local_refs` | `test_store_local_refs` | Raw `local_store_t` lineage-creation and ref contract using 80-byte bodies (no `store_io` dependency): (1) **unpaused concurrent first `open` stress after `fork`:** starting with `<lineage_root>` absent, parent forks 2 child processes synchronized via `O_CLOEXEC` pipes so each calls `local_store_t::open` (`create_if_missing = true`) after `fork`; both `open` calls succeed, exactly one `.meta/token_seq` exists afterwards (`st_nlink == 1`, valid 20-byte `H5OSSEQ1` record), a ref `"b0"` created by child 0 (`E_0`) is immediately visible to child 1 via `get_ref("b0")` with token `E_0`, and child 1 creating `"b1"` receives `E_1 != E_0`; this case does **not** assert how many `link` calls lost or that either child saw `EEXIST` (the deterministic interleaving is in `store_lineage_hooks`); (1a) **leftover staged file:** a layout without `.meta/token_seq` whose only entry is one staged file in `.tmp/` opens with `create_if_missing = true`, installs the counter, and leaves that staged file in place; (2) **empty layout without counter vs data without counter:** an empty pre-created layout directory tree lacking `.meta/token_seq` returns `errc_t::not_found` when `create_if_missing = false` (creating nothing) and succeeds when `create_if_missing = true` by installing `.meta/token_seq` (`last_seq = 0`), whereas a layout lacking `.meta/token_seq` (or `.meta/`) that has any data entry in `refs/`, `.meta/tokens/`, `packs/`, `nodes/`, or `commits/` fails with `errc_t::corrupt` both with `create_if_missing = false` and `create_if_missing = true` without creating `.meta/token_seq` (and `get_ref` / `put_ref` on an open handle after counter deletion fail with `corrupt` / `{failed_pre_cas, corrupt}`); (3) **CAS and opaque tokens:** `get_ref` on missing branch returns `not_found`; `put_ref` (`if_none_match_star_t`) creates `refs/<branch>` and `.meta/tokens/<branch>` (`ok`, non-empty `E_0`) and duplicate create returns `{lost, precondition_failed}`; `put_ref` (`if_match_t{E_0}`) returns `{ok, ok, E_1}` (`E_1 != E_0`) and stale `E_0` returns `lost`; writing **identical 80 bytes** back with `if_match_t{E_1}` mints `E_2` (`E_2 != E_0 && E_2 != E_1`) and retires `E_1`; `if_match_t` on missing branch returns `lost`; deleting `.meta/tokens/<branch>` repairs on `get_ref` to a fresh token `E_3` (`E_3 != E_0 && E_3 != E_1 && E_3 != E_2`, comparing tokens only for equality); (4) **255-byte branch name round-trip** succeeds and 256-char branch returns `invalid_argument`; (5) **ref body size ceiling (`80` B):** `put_ref` with an `81`-byte (or `0`-byte) body fails before staging with `{failed_pre_cas, errc_t::invalid_argument}`, and a stored `81`-byte (or sparse `1 MiB`) `refs/<branch>` file fails with `errc_t::corrupt` in `get_ref` and `{failed_pre_cas, errc_t::corrupt}` in `put_ref` before allocation. | Treating a leftover `.tmp/` file as a data entry wedges a lineage after a crash during first creation; re-initializing a missing counter when data entries exist breaks token non-reusability; failing to recover an empty counterless layout wedges a lineage after a pre-`link` crash; accepting an `81`-byte body in `put_ref` writes an unreadable corrupt ref. |
| `store_ref_cas` | `test_store_ref_cas` | Typed `store_io` ref lifecycle (`create_ref`, `advance_ref`, `read_ref`): `create_ref` mints non-zero `(g_0, i_0)` and returns `cas_outcome_t::ok` with `E_0`; duplicate `create_ref` returns `lost` (`precondition_failed`) without modifying the ref; `advance_ref` with `prior` (`E_0`) returns `ok` with `E_1 != E_0`, preserves `head.incarnation == i_0`, and mints `head.generation != g_0`; `advance_ref` with stale `prior` (`E_0`) returns `lost`; **255-byte branch name round-trip** succeeds end to end through `write_commit`, `create_ref`, `read_ref`, `advance_ref`, and `read_commit`; raw `put_ref` writing identical 80-byte ref payload back with `if_match_t{E_1}` yields `E_2` (`E_2 != E_0 && E_2 != E_1`) and retires `E_1` (`lost`); writing a `< 80`-byte (`1..79` B) ref body through **raw `put_ref`** (so `.meta/tokens/<branch>` matches the short body) causes typed `read_ref` to return `errc_t::short_object`, whereas a separate **in-place mutation** of `refs/<branch>` on disk (1-bit flip or in-place truncation breaking `.meta/tokens/<branch>` `body_sha256`), a stored `81`-byte ref file, or an 80-byte bad-CRC/zero-ID body written via raw `put_ref` causes `read_ref` to return `errc_t::corrupt`. | Truncating `refs/<branch>` in place on disk trips `.meta/tokens/<branch>` SHA-256 verification (`corrupt`) before `decode_ref` runs, leaving `read_ref`'s `short_object` path untested unless the short ref is written via raw `put_ref`; deriving tokens from payload hashes reuses `E_1` on identical 80-byte ABA writes; failing to preserve `prior.head.incarnation` breaks M5 reconciliation. |
| `store_token_crash` | `test_store_token_crash` | Typed `store_io` crash recovery and `.meta` corruption handling (section 3.4): (1) after `create_ref` (`E_0`) and `advance_ref` (`E_1`), unlinking `.meta/tokens/<branch>` (simulating a crash between `link`/`rename` of `refs/<branch>` and token-record persistence) and separately leaving a stale `.meta/tokens/<branch>` after an atomic `refs/<branch>` replacement both cause the next `read_ref` (under the `LOCK_EX` recovery barrier) to allocate a fresh token `E_2` (`E_2 != E_0 && E_2 != E_1`), reject stale `advance_ref` with `E_1` (`lost`), and accept `advance_ref` with `E_2` (`ok`); (2) **absent `token_seq` in a lineage with data**: unlinking `.meta/token_seq` (and separately removing `.meta/` after removing its children) in a lineage containing committed objects/refs causes `read_ref` to return `errc_t::corrupt`, `advance_ref` / `create_ref` to return `{cas_outcome_t::failed_pre_cas, errc_t::corrupt}`, and a fresh `local_store_t::open` (with `create_if_missing = false` and `create_if_missing = true`) to return `errc_t::corrupt` without re-creating `.meta/token_seq`. | Treating missing/stale `.meta/tokens/<branch>` as unrecoverable wedges a branch after an interrupted CAS, whereas re-initializing a missing `.meta/token_seq` when data entries exist resets the monotonic counter to `0` and allows old tokens to match again. |
| `store_base` | `test_store_base` | External base binding and full-stream verification (`poc/CHARTER.md:67-68,192`; `sections/evaluation.tex:102-104`): (1) **missing base read**: `read_base_range` on a non-existent `<external_root>/<binding.key>` (and after deleting an existing base file) returns `errc_t::not_found` under both `base_verify_t::off` and `base_verify_t::on` and leaves `0xA5`-filled `out` untouched; (2) shortened base (`actual < binding.size` -> `short_object`), lengthened base (`actual > binding.size` -> `corrupt`), and slice past `binding.size` (`short_object`) are detected on every call; non-empty `binding.version` returns `unsupported` on `local_store_t`; (3) **local `base_verify_state_t` invariance and seeded-state mutation check**: on a `16,384`-byte base file with recorded `binding.sha256`, a passing `read_base_range` `[0, 64)` under `base_verify_t::on` on `local_store_t` succeeds **and leaves the caller's `base_verify_state_t` unchanged** (unpopulated); flipping 1 byte in place at offset `12,000` (**outside** `[0, 64)`, preserving size) succeeds under `base_verify_t::off` and fails with `errc_t::corrupt` (leaving `0xA5` `out` untouched) under `base_verify_t::on` with a fresh `base_verify_state_t`; and in a **separate case** that explicitly seeds a matching `base_verify_state_t` for `binding`, mutates byte `12,000` in place, and calls `read_base_range` `[0, 64)` with `base_verify_t::on` and `&seeded_state`, the call still fails with `errc_t::corrupt` (because `local_store_t` has `supports_external_versions == false` and never trusts `verify_state`); (4) with `verify == on` and `!binding.sha256.has_value()`, `read_base_range` checks `size == binding.size`, skips SHA-256, leaves `state` unchanged, and succeeds. | Populating or trusting `base_verify_state_t` when `supports_external_versions == false` violates section 5.3 and misses an in-place overwrite of the unversioned POSIX file on subsequent verified reads; hashing only the requested `[0, 64)` slice misses corruption at offset `12,000`; omitting the missing-base case leaves `not_found` untested in `read_base_range`. |
| `store_integrity` | `test_store_integrity` | Storage-object integrity, pre-allocation size ceilings, SHA-256 vs CRC separation, and header-cache size enforcement (`poc/CHARTER.md:67,192`; `sections/evaluation.tex:55-57`), using a fresh fixture and cold cache per fault case: (1) for `pack`, `node`, and `commit`, missing file -> `not_found`, mid-header and mid-body/CRC truncation -> `short_object`, and +1 trailing byte or 1-bit flip -> `corrupt`; for `ref`, missing branch -> `not_found`, short ref (`1..79` B, mid-header and mid-body/CRC) written through **raw `put_ref`** -> `short_object` via `read_ref`, and **separate in-place mutation** of `refs/<branch>` on disk (1-bit flip or in-place truncation mismatches `.meta/tokens/<branch>` `body_sha256`) as well as raw-`put_ref` 80-byte CRC/field corruption -> `corrupt` via `read_ref`; (2) **oversized-object rejection per class before allocation**: sparse files exceeding each class maximum (`pack` at `301,989,953` B and `1 TiB`; `node` at `12,321` B and `1 GiB`; `commit` at `9,660` B and `1 GiB`; `ref` at `81` B and `1 MiB`) fail immediately with `errc_t::corrupt` via `read_pack`, `read_node`, `read_commit`, and `read_ref`; (3) **separating SHA-256 check from CRC check**: storing a valid-CRC encoded `pack`, `node`, and `commit` under a different valid 64-hex key `wrong_id != format_hex64(*sha256(bytes))` makes `read_pack`, `read_node`, and `read_commit` fail with `errc_t::corrupt` (while `read_pack_page` on `wrong_id` succeeds), and storing a 1-bit-corrupted (bad-CRC) `pack`, `node`, and `commit` under its **recomputed** whole-file SHA-256 key `format_hex64(*sha256(corrupt_bytes))` also makes `read_pack`, `read_node`, and `read_commit` fail with `errc_t::corrupt`; (4) in a 3-page pack, flipping 1 bit in page 1 fails `read_pack_page` on page 1 (`corrupt`) while pages 0 and 2 succeed; (5) **pack truncation and growth on a `pack_header_cache_t` hit**: after populating `pack_header_cache_t` via a valid `read_pack_page` on page 0, truncating 1 byte off the trailing CRC table causes the next `read_pack_page` on page 0 **using the warm `hdr_cache`** to return `errc_t::short_object` (and appending 1 byte returns `errc_t::corrupt`); (6) `0xA5`-prefilled output spans stay all-`0xA5` on every error. | Without the valid-CRC/wrong-key and bad-CRC/matching-key pair (using `sha256` + `format_hex64`), a reader omitting whole-object SHA-256 or per-page/trailing CRC-32C passes a naive 1-bit flip test; truncating `refs/<branch>` in place triggers token-digest `corrupt` instead of testing `read_ref`'s `short_object` branch; skipping `stat_immutable` on a `pack_header_cache_t` hit misses pack truncation; allocating before checking class ceilings OOMs on sparse 1 TiB files. |
| `store_reopen` | `test_store_reopen` | Multi-process persistence, post-exit range reads of all three immutable classes, and post-exit conditional ref advance (`poc/CHARTER.md:192`): parent creates `scratch_dir_t` (`lineage_root`, `external_root`, and `<root>/manifest.txt`—opening **no** `local_store_t` in the parent) and runs three sequential child processes via `fork` + `execv`, checking `waitpid` (`WIFEXITED(st) && WEXITSTATUS(st) == 0`) after each: (1) `--write <lineage> <ext> <manifest>` opens its own `local_store_t`, writes a 3-page pack, leaf node, root commit `C_0`, and branch `"main"` (`create_ref` -> `E_0`, `head_0`), writes `pack_id`, `node_id`, `C_0`, `E_0`, `head_0`, and expected byte digests into `<manifest>`, closes the store, and exits; (2) `--advance <lineage> <ext> <manifest>` opens a fresh `local_store_t` (`create_if_missing = false`), parses `<manifest>`, performs **post-exit byte-range reads (`get_immutable_range`) on `packs/<pack_id>`** (header `[0, 64)`, page slices, CRC table `[12352, 12364)`, plus `read_pack_page` on pages `0..2`), **`nodes/<node_id>`** (header `[0, 32)` and 48-byte slot ranges `[32 + 48*i, +48)` for slots `0, 1, 2, 255`), and **`commits/<C_0>`** (fixed header `[0, 176)` and variable tail + CRC `[176, 180 + var_section_bytes)`), alongside whole-object `read_pack`/`read_node`/`read_commit`; calls `read_ref("main")` and checks `version_token == E_0` and `head == head_0`; writes child commit `C_1` (`parent_id = C_0`), performs a **conditional advance** `advance_ref(store, "main", loaded_0, C_1)` with the persisted `E_0` (`cas_outcome_t::ok`, `E_1 != E_0`, `incarnation == head_0.incarnation`), verifies a **stale-token advance** reusing `loaded_0` (`E_0`) returns `cas_outcome_t::lost` (`precondition_failed`) and duplicate `create_ref("main", C_1)` returns `lost`, appends `C_1`, `E_1`, `head_1` to `<manifest>`, and exits; (3) `--verify <lineage> <ext> <manifest>` opens a third fresh `local_store_t` (`create_if_missing = false`), verifies `read_ref("main")` equals `(head_1, E_1)`, range-reads `commits/<C_1>`, verifies stale `if_match_t{E_0}` still returns `lost`, and exits. | Only testing whole-object `read_node`/`read_commit` leaves post-exit range reads of nodes and commits untested; stopping after read-only reopen fails to verify that `.meta/token_seq` and `.meta/tokens/main` support conditional `If-Match` advances and stale-token `lost` rejection in a new process; passing expectations via a manifest file and checking `waitpid` prevents a crashing writer or mismatched IDs from passing silently. |
| `store_ref_race` | `test_store_ref_race` | Cross-process `flock` exclusion check and multi-process CAS stress (`poc/CHARTER.md:72`), registered in CTest **only** when `OBJSTORE_ENABLE_TEST_HOOKS` is `ON` (default `OFF`): (1) **Deterministic `If-Match` lock-exclusion check:** parent seeds `C_0`, `C_1`, and branch `"lock_probe"` (`create_ref` -> `(H_0, E_0)`) in a scoped `local_store_t` **destroyed before `fork()`**, creates `O_CLOEXEC` `paused_pipe`, `resume_pipe` and `result_pipe`, and forks 1 child writer; after `fork()`, the child closes unused pipe ends, calls `objstore::test_hooks::reset()`, installs a callback for `point_t::after_cas_compare` that writes 1 byte `'P'` to `paused_pipe[1]` and blocks reading `resume_pipe[0]`, opens **its own** `local_store_t`, reads `(H_0, E_0)`, and calls `advance_ref("lock_probe", prior, C_1)`; the parent closes its copies of the child's write ends and, within one monotonic deadline (`15 s`) for every wait, requires `'P'` on `paused_pipe[0]` before EOF (failing if the hook did not fire), opens `<lineage_root>/.lock` with its own independent descriptor (`O_RDWR \| O_NOFOLLOW \| O_CLOEXEC`), requires **both** `flock(probe_fd, LOCK_EX \| LOCK_NB) == -1` **and** `flock(probe_fd, LOCK_SH \| LOCK_NB) == -1`, each with `errno == EWOULDBLOCK`, closes `probe_fd`, and closes `resume_pipe[1]` to release the child; the child writes the `advance_ref` outcome and its `objstore::test_hooks::lock_events()` log to `result_pipe[1]` and exits; the parent reads them, reaps the child (`WIFEXITED && WEXITSTATUS == 0`), asserts the outcome `ok`, asserts that the log contains `compare_ok` and `rename_done` after one `acquire_ex` and before the next `release` with no `release` between them, and verifies `read_ref("lock_probe")` advanced to `C_1` (`E_1 != E_0`); a timeout, early EOF or abnormal exit fails the test after `SIGKILL` and reaping of the child; (2) **8-process creation stress race (`If-None-Match: *`, `N = 8`):** parent forks 8 children synchronized on `O_CLOEXEC` `ready_pipe`/`release_pipe`/`result_pipe[k]`; each child opens its own `local_store_t` after `fork()`, signals `'R'`, and on simultaneous release calls `create_ref("race", C_k)`; parent collects every result and reaps all 8 within one monotonic deadline (`15 s`; on timeout or abnormal exit all remaining children are killed and reaped and the test fails) and asserts **exactly 1 `cas_outcome_t::ok` and 7 `cas_outcome_t::lost`**, with `read_ref("race")` matching the sole winner's `(attempted_head, version_token)`; (3) **8-process advance stress race (`If-Match`, `N = 8`):** 8 fresh forked children each open their own `local_store_t`, read `(H_0, E_0)` from `"race"`, signal `'R'`, and on simultaneous release call `advance_ref("race", prior, C'_k)`; under the same deadline and reaping rules the parent asserts **exactly 1 `ok` and 7 `lost`**, with `read_ref("race")` matching the winner's head and `incarnation == H_0.incarnation`. The stress rounds claim only single-winner outcome consistency; subtest (1) is the exclusion evidence. | The parent's non-blocking probes show that the child holds `LOCK_EX` on the named inode while paused. After the callback resumes, the event log checks for a `release` before `rename_done`, even if the writer reacquires the lock before `rename`. Neither check proves that the lock stays held through the durability steps after `rename`. If the hook is inactive, the parent fails on EOF or timeout without `'P'`. |
| `store_lineage_hooks` | `test_store_lineage_hooks` | Lineage creation interleavings, containment recheck, and directory syncs, registered in CTest **only** when `OBJSTORE_ENABLE_TEST_HOOKS` is `ON`; children use the pause protocol and deadline rules of section 7.1: (1) **paused-link creation (D25):** with `<lineage_root>` absent, child B installs a callback at `point_t::before_initial_link` that reports `'P'` and blocks; after `'P'`, child A (no callback) opens with `create_if_missing = true`, creates ref `"a"` and reports its token `E_A`; the parent then releases B; B reports through its result pipe that `initial_link_eexist()` increased by exactly 1 during its `open`, B's `open` succeeds, the 20-byte `.meta/token_seq` read raw by the parent equals the bytes it held after A issued `E_A`, and the next token B issues (creating ref `"b"`) differs from `E_A`; (2) **data re-check interleaving (D27):** with `<lineage_root>` absent, child B (`create_if_missing = true`) installs a callback at `point_t::after_lineage_mkdir` that reports `'P'` and blocks, so B has already found `.meta/token_seq` absent; after `'P'`, child A opens with `create_if_missing = true`, installs the counter, writes one pack, and exits; the parent then releases B, which creates or tolerates the layout directories, finds data entries in step 4, records through a callback at `point_t::after_data_probe` that it reached the re-check, finds `.meta/token_seq` present, and opens successfully instead of returning `corrupt`; (3) **containment recheck (D22):** in-process, two sub-cases using a callback at `point_t::after_lineage_mkdir`: (3a) the callback replaces the just-created `<lineage_root>` with a symlink to a directory inside `external_root`, and `local_store_t::open` returns `errc_t::io_error` (the `O_NOFOLLOW` open of the root rejects the symlink); (3b) the callback renames the just-created `<lineage_root>` away and renames a real directory that is itself an ancestor of `external_root` into its place, and `open` returns `errc_t::invalid_argument` from the repeated ancestry walk; in both sub-cases no layout directory or `.lock` is created inside `external_root`; (4) **every open is durable (D20):** in-process, using `fsync_dir_count`, opening an existing lineage adds exactly one sync each of `meta`, `lineage_root` and `lineage_parent`, and in case (1) child B (the `EEXIST` loser) reports the same three increments; (5) **per-call read sync (D21):** in-process, each successful `get_immutable`, `get_immutable_range` and `stat_immutable` adds exactly one sync of its kind (`packs`, `nodes` or `commits`) and no other; after `fail_next_fsync_dir(packs)`, the next `get_immutable_range` on a pack returns `errc_t::io_error` and leaves its `0xA5`-filled output untouched, and a retry succeeds. | Installing the counter with `rename` instead of `link`, or reinitializing it on the losing path, changes `.meta/token_seq` after `E_A` and can reissue `E_A`; returning `corrupt` without the re-check fails case (2); skipping the containment recheck lets layout directories appear inside `external_root`; syncing only on the creating path or caching a per-kind synced flag gives the wrong `fsync_dir_count`; ignoring a failed read sync returns success. |

### 7.3 Charter M1 and revision-evidence traceability

Every required M1 exit-evidence check (`poc/CHARTER.md:192`) and round-1 /
round-2 revision invariant maps to named CTest targets in section 7.2:

| Requirement / revision invariant | CTest target(s) | Verification coverage |
| --- | --- | --- |
| Post-exit byte-range reads of packs, nodes, and commits | `store_reopen` | `get_immutable_range` across `packs/<id>`, `nodes/<id>`, and `commits/<id>`, plus `read_pack_page` across all pages, in a fresh `fork` + `execv` child after writer exit. |
| Post-exit conditional token persistence, `If-Match` advance (`ok`), and stale-token rejection (`lost`) | `store_reopen` | `--advance` and `--verify` child processes reopen the lineage, advance `"main"` from persisted `E_0` to `E_1 != E_0`, and confirm `E_0` returns `lost`. |
| Concurrent first `open` of a new lineage after `fork` (section 3.1; D25) | `store_lineage_hooks`, `store_local_refs` | Deterministic: an opener paused before its initial `link` loses with `EEXIST` after another opener issued `E_A`; the counter is unchanged and the loser's next token differs from `E_A`. Stress: two unpaused openers both succeed, one valid counter exists, refs are mutually visible, and tokens differ. |
| Every successful `open` makes the lineage durable (section 3.1; D20) | `store_lineage_hooks` | Opening an existing lineage and the `EEXIST`-loser open each sync `.meta`, `<lineage_root>` and its parent once, counted by `fsync_dir_count`. |
| Containment recheck after creating the lineage root (sections 3.1 and 3.5; D22) | `store_lineage_hooks` | A symlink swapped in at `after_lineage_mkdir` makes `open` return `io_error`; a real directory that is an ancestor of `external_root` swapped in at that point makes `open` return `invalid_argument`; neither creates directories inside `external_root`. |
| Data re-check during concurrent creation and a leftover staged file (section 3.1; D23, D27) | `store_lineage_hooks`, `store_local_refs` | An opener paused at `after_lineage_mkdir` reaches `after_data_probe` and succeeds after another opener installs the counter and writes a pack; a counterless layout with only a staged `.tmp/` file opens and keeps that file. |
| Data without `.meta/token_seq` (`corrupt`) and empty layout without `.meta/token_seq` recovery (section 3.1) | `store_local_refs`, `store_token_crash` | Data entries in `refs/`, `.meta/tokens/`, `packs/`, `nodes/`, or `commits/` without `.meta/token_seq` return `errc_t::corrupt` with `create_if_missing` both `false` and `true` (and on `get_ref`/`put_ref`/`read_ref`/`create_ref`/`advance_ref`); an empty layout without `.meta/token_seq` returns `not_found` (`create_if_missing = false`) and installs `.meta/token_seq` (`create_if_missing = true`). |
| Immutable reads after a per-call kind-directory `fsync_dir` and crash-simulation limit (section 3.3; D21) | `store_lineage_hooks`, `store_local_immutable` | Each successful `stat_immutable`, `get_immutable`, and `get_immutable_range` syncs its kind directory exactly once (counted), an injected sync failure returns `io_error` with unchanged output and a retry succeeds; section 7.1 documents that a power/kernel crash between `link` and `fsync_dir` is not simulated in user-space CTest. |
| Symlinked `external_root` bound to a retained directory descriptor at `open` and `ELOOP` / `ENOTDIR` symlink rejection (sections 3.1 and 3.5; section 7.2) | `store_local_immutable` | `external_root` given as a symlink is opened and checked by `st_dev`/`st_ino` ancestry at `open`; retargeting that symlink to `<lineage_root>` later cannot reach lineage files; leaf and intermediate symlinks under `external_root` fail with `errc_t::io_error` whether the OS reports `ELOOP` or `ENOTDIR`. |
| Missing external base read (`errc_t::not_found`) | `store_base`, `store_local_immutable` | `read_base_range` (with `base_verify_t::off` and `on`), `stat_external`, and `get_external_range` return `errc_t::not_found` and leave output spans untouched. |
| Local `base_verify_state_t` unchanged after verified read, plus seeded-state in-place mutation (`corrupt`) (section 7.2) | `store_base` | Verified local `read_base_range` leaves `base_verify_state_t` unchanged; a separate case seeds a matching `base_verify_state_t`, mutates byte `12,000` in place, and verifies `errc_t::corrupt`. |
| `put_ref` `> 80`-byte (`81`-byte) body `invalid_argument` and stored `81`-byte ref `corrupt` (sections 2.3 and 3.4) | `store_local_refs`, `store_ref_cas`, `store_integrity` | `put_ref` with an `81`-byte body returns `{failed_pre_cas, invalid_argument}` before staging; a stored `81`-byte (or sparse `1 MiB`) ref returns `corrupt` in `get_ref`, `{failed_pre_cas, corrupt}` in `put_ref`, and `corrupt` in `read_ref` before allocation. |
| `get_immutable` `max_size` clamped to `min(max_size, class_max(kind))` and oversized-object `corrupt` before allocation (section 2.3) | `store_local_immutable`, `store_integrity` | `get_immutable` with `max_size > class_max(kind)` (e.g. `UINT64_MAX`) still rejects `class_max(kind) + 1` files (`301,989,953` B pack, `12,321` B node, `9,660` B commit) with `errc_t::corrupt` before allocation, matching `read_pack`/`read_node`/`read_commit`/`read_ref`. |
| Short ref via raw `put_ref` (`short_object`) vs in-place ref mutation (`corrupt`), `sha256` + `format_hex64` key mismatch checks, and equality-only token comparisons (section 7.2) | `store_ref_cas`, `store_integrity`, `store_local_refs`, `store_token_crash` | Short (`1..79` B) refs written via raw `put_ref` return `short_object` in `read_ref`; separate in-place disk mutations of `refs/<branch>` return `corrupt`; wrong-key/bad-CRC fixtures compute keys with `format_hex64(*sha256(...))`; all token assertions use `==` / `!=` only. |
| 255-byte branch name round-trip within `NAME_MAX = 255` | `store_local_refs`, `store_ref_cas`, `store_codec_commit`, `store_hash` | Raw `put_ref`/`get_ref`, typed `write_commit`/`create_ref`/`read_ref`/`advance_ref`/`read_commit`, commit codec, and `validate_branch_name` accept 255-byte branches and reject 256-byte branches. |
| Pack truncation (`short_object`) and trailing-byte growth (`corrupt`) on a warm `pack_header_cache_t` hit | `store_integrity` | `read_pack_page` with a populated `pack_header_cache_t` detects `-1` B truncation (`short_object`) and `+1` B growth (`corrupt`). |
| Deterministic `flock(LOCK_EX)` exclusion under the `after_cas_compare` hook and 8-process CAS stress races (sections 6.2 and 7.2; D26) | `store_ref_race` | Registered only when `OBJSTORE_ENABLE_TEST_HOOKS=ON` (fails if the hook is inactive): while the `If-Match` child writer is paused after its comparison, the parent's `LOCK_EX \| LOCK_NB` and `LOCK_SH \| LOCK_NB` probes both fail with `EWOULDBLOCK`, and the child's lock-event log has indices `acquire_ex < compare_ok < rename_done < release` with no `release` between `acquire_ex` and `rename_done`; 8-process creation and advance stress rounds each assert 1 `ok` and 7 `lost`. |

---

---

## 8. Implementation order

Every step must compile, link, and pass its gate before the next step begins.
`objstore/CMakeLists.txt` registers **only** the library translation units
(`OBJSTORE_STORE_SOURCES`) and test executables (`OBJSTORE_STORE_TESTS`) that
exist at that step—never pre-registering unimplemented test targets and never
using `if(EXISTS ...)` or `file(GLOB ...)`. Build directories live outside the
working tree under `build/hdf5/debug/...`; every `ctest` command is chained on
`cmake --build` with `&&` and passes `--no-tests=error` so neither stale
binaries nor an unmatched `-R` filter can produce a false pass. Cumulative
registered M1 test counts across Steps 1 to 8 are `0, 1, 5, 7, 10, 11, 14, 14`
with hooks `ON` and `0, 1, 5, 7, 10, 11, 12, 12` with hooks `OFF` (with
`store_ref_race` and `store_lineage_hooks` registered in Steps 7 and 8 only when
`OBJSTORE_ENABLE_TEST_HOOKS=ON`). With the `11` M0 tests and HDF5 `ON`, the
total is `25` CTest tests (`14` M1 plus `11` M0) with hooks `ON` and `23`
(`12` M1 plus `11` M0) with hooks `OFF` (D28).

1. **Step 1 — CMake split and `error.hpp` skeleton:**
   - Add `include/objstore/error.hpp` and `src/store/error.cpp`.
   - Update `objstore/CMakeLists.txt` as specified in section 6.2, initially
     setting:
     - `OBJSTORE_STORE_SOURCES` to `src/store/error.cpp`;
     - `OBJSTORE_STORE_TESTS` to empty (`set(OBJSTORE_STORE_TESTS)`);
     - `OBJSTORE_ENABLE_TEST_HOOKS` (`OFF` by default) and `OBJSTORE_WITH_HDF5`
       (`AUTO` | `ON` | `OFF`).
   - **Gate:**
     - Configure and build `build/hdf5/debug/object-store-vfd-m1` with
       `-DCMAKE_BUILD_TYPE=Debug -DOBJSTORE_WITH_HDF5=OFF` (`objstore_store`
       compiles and archives cleanly with zero HDF5 dependency and hooks `OFF`;
       0 M1 tests are registered in this step).
     - Configure, build, and run
       `ctest --test-dir build/hdf5/debug/object-store-vfd-m1-hdf5 --no-tests=error --output-on-failure`
       with `-DCMAKE_BUILD_TYPE=Debug -DOBJSTORE_WITH_HDF5=ON -DCMAKE_PREFIX_PATH=<hdf5-install>`
       (`11/11` existing M0 probe tests build and pass).

2. **Step 2 — SHA-256, Castagnoli CRC-32C, CSPRNG IDs, abstract contract, and syntax validators:**
   - Implement `include/objstore/hash.hpp` and `src/store/hash.cpp` (OpenSSL EVP
     SHA-256 returning errors on EVP failure, `RAND_bytes` `mint_id128`,
     internal 256-entry reflected Castagnoli `0x82F63B78` CRC-32C table, strict
     lowercase hex codecs), `include/objstore/object_store.hpp` (including
     `get_immutable(kind, id, max_size)` per section 2.3), and
     `src/store/object_store.cpp` (`kind_prefix` and key/branch/external-key
     validators).
   - Add `tests/store/store_test_common.hpp` (exception-throwing `CHECK` macro,
     `run_test_main`, and `scratch_dir_t` with disjoint `lineage_root()` and
     `external_root()`) and `tests/store/test_store_hash.cpp`.
   - In `objstore/CMakeLists.txt`, append `src/store/hash.cpp` and
     `src/store/object_store.cpp` to `OBJSTORE_STORE_SOURCES`, and set
     `OBJSTORE_STORE_TESTS` to `store_hash`.
   - **Gate (1 M1 test):**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_hash$' --no-tests=error --output-on-failure`.

3. **Step 3 — Experimental binary codecs (pack, node, commit, ref):**
   - Implement `include/objstore/format.hpp` (including
     `k_default_pack_target = 16ULL << 20` and class ceiling constants
     `k_max_pack_bytes`, `k_node_total_bytes_m1`, `k_max_commit_bytes`,
     `k_ref_encoded_size`) and `src/store/format.cpp`.
   - Add `tests/store/test_store_codec_pack.cpp`,
     `tests/store/test_store_codec_node.cpp`,
     `tests/store/test_store_codec_commit.cpp`, and
     `tests/store/test_store_codec_ref.cpp`, asserting exact worked-example byte
     lengths (`12364`, `12320`, `203`, `80`), ref CRC `0xe4a3f4ee`, and
     recomputing header and trailing CRCs in every structural/field rejection
     fixture so each target validation branch is reached.
   - In `objstore/CMakeLists.txt`, append `src/store/format.cpp` to
     `OBJSTORE_STORE_SOURCES` and append `store_codec_pack`, `store_codec_node`,
     `store_codec_commit`, and `store_codec_ref` to `OBJSTORE_STORE_TESTS`.
   - **Gate (5 M1 tests):**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_codec_(pack|node|commit|ref)$' --no-tests=error --output-on-failure`.

4. **Step 4 — Complete local POSIX backend (`local_store_t`) and raw backend tests:**
   - Implement `include/objstore/local_store.hpp` and the complete
     `src/store/local_store.cpp` in one step so every virtual method of
     `local_store_t` is defined together:
     - `open` validating non-empty disjoint `lineage_root` and `external_root`,
       opening `.lock` with `O_CLOEXEC`, creating a new lineage atomically via
       lock-free staged `link(2)` of `.meta/token_seq` (`last_seq = 0`) and
       directory syncs, completing creation on an empty layout lacking
       `.meta/token_seq`, and rejecting any lineage that has data entries
       without `.meta/token_seq` with `errc_t::corrupt` (sections 3.1 and 3.4),
       re-checking `.meta/token_seq` in the non-creating path before returning
       `corrupt` (D23), rechecking containment through a retained
       `<lineage_root>` descriptor after creating the lineage (D22), and
       calling `make_lineage_durable()` on every successful open (D20);
     - `.tmp/` `stage_temp_file` (`write` + `fsync` + `close`), `fsync_dir`,
       `put_immutable` (`link` + `EEXIST` byte-equality `fsync` + `fsync_dir` vs
       `conflict`), `stat_immutable`, `get_immutable` (rejecting files `> max_size`
       with `errc_t::corrupt` before allocation), and `get_immutable_range`,
       with an unconditional per-call `fsync_dir` of the kind directory before
       every successful immutable read returns (D21) and a missing `.tmp/`
       reported as `errc_t::corrupt` (D24);
     - `stat_external` and `get_external_range` traversing intermediate path
       components with `openat(..., O_NOFOLLOW | O_DIRECTORY)` and opening leaf
       files with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` + `fstat`
       regular-file enforcement (section 3.5);
     - `get_ref` and `put_ref` (`if_none_match_star_t` and `if_match_t`) under
       `LOCK_EX` with the ref recovery barrier (`fsync` ref file, sync `refs/`
       and `.meta/tokens/`), `.meta/tokens/<branch>` (no `.tok` suffix), 80-byte
       ref size ceiling, ambiguous `link`/`rename` errno classification
       (`cas_outcome_t::unknown` with `errc_t::uncertain`);
     - only under `#ifdef OBJSTORE_ENABLE_TEST_HOOKS` (D28): calls to the hook
       points `after_lineage_mkdir`, `after_data_probe`, `before_initial_link`,
       and `after_cas_compare`, a per-target count of every `fsync_dir` call, the
       `initial_link_eexist` counter,
       a one-shot injected `fsync_dir` failure (`EIO`, mapped to
       `errc_t::io_error`), and lock-event recording in `put_ref`.
   - Add `include/objstore/test_hooks.hpp` (declarations inside
     `#ifdef OBJSTORE_ENABLE_TEST_HOOKS`, namespace `objstore::test_hooks`) and
     `src/store/test_hooks.cpp` (D28).
   - Add `tests/store/test_store_local_immutable.cpp` and
     `tests/store/test_store_local_refs.cpp` (exercising raw `get_ref`/`put_ref`
     with hand-encoded 80-byte bodies, 255-byte branch names, oversized ref
     rejection, `.meta/tokens/<branch>` repair, missing `.meta/token_seq`
     rejection, and the new lineage-creation cases—unpaused concurrent first
     open by two forked children, each opening independently after `fork()`, a
     leftover staged `.tmp/` file in a counterless layout, data
     entries without `.meta/token_seq` counter, and empty layout directories
     without `.meta/token_seq` counter—without depending on `store_io`).
   - In `objstore/CMakeLists.txt`, append `src/store/local_store.cpp` to
     `OBJSTORE_STORE_SOURCES`, add `src/store/test_hooks.cpp` to
     `objstore_store` only when `OBJSTORE_ENABLE_TEST_HOOKS=ON`, and append
     `store_local_immutable` and `store_local_refs` to `OBJSTORE_STORE_TESTS`.
   - **Gate (7 M1 tests):**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_local_(immutable|refs)$' --no-tests=error --output-on-failure`,
     verifying `store_local_immutable` and `store_local_refs` including the new
     `store_local_refs` creation tests: concurrent first open (two forked children,
     each opening the same new lineage independently after `fork()`, both
     succeeding with exactly one valid `.meta/token_seq` and cross-process ref
     visibility, without asserting which `link` lost), a counterless layout with
     only a leftover staged `.tmp/` file opening cleanly and keeping that file,
     data without counter (`errc_t::corrupt` with and without `create_if_missing`),
     and empty layout without counter (`create_if_missing = true` installing
     `.meta/token_seq` cleanly).

5. **Step 5 — Typed store I/O (`store_io`), typed ref helpers, and external base verification:**
   - Implement `include/objstore/store_io.hpp` and `src/store/store_io.cpp`:
     - `write_pack`/`read_pack`/`read_pack_page` (checking `stat_immutable` on
       every call, including `pack_header_cache_t` hits), `write_node`/`read_node`,
       and `write_commit`/`read_commit` (passing class `max_size` ceilings into
       `get_immutable` and verifying upload receipts);
     - typed ref helpers `read_ref`, `create_ref`, and `advance_ref`;
     - `read_base_range` enforcing `stat_external` bound-size checks on every
       call and streaming full-object SHA-256 on every verified call whenever
       immutable external snapshots are unavailable (section 5.3).
   - Add `tests/store/test_store_ref_cas.cpp`,
     `tests/store/test_store_token_crash.cpp`, and
     `tests/store/test_store_base.cpp`.
   - In `objstore/CMakeLists.txt`, append `src/store/store_io.cpp` to
     `OBJSTORE_STORE_SOURCES` and append `store_ref_cas`, `store_token_crash`,
     and `store_base` to `OBJSTORE_STORE_TESTS`.
   - **Gate (10 M1 tests):**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_(ref_cas|token_crash|base)$' --no-tests=error --output-on-failure`.

6. **Step 6 — End-to-end integrity, size-ceiling, SHA-256/CRC separation, and warm header-cache matrix:**
   - Implement `tests/store/test_store_integrity.cpp` covering isolated
     cold-cache fixtures per fault case across all four object kinds, sparse
     oversized-object rejection per class, independent SHA-256 vs CRC-32C fault
     isolation (valid-CRC object under wrong key vs bad-CRC object under
     matching SHA-256 key), multi-page `read_pack_page` error isolation, pack
     truncation/growth detection on a warm `pack_header_cache_t` hit, and
     untouched `0xA5` sentinel spans.
   - In `objstore/CMakeLists.txt`, append `store_integrity` to
     `OBJSTORE_STORE_TESTS`.
   - **Gate (11 M1 tests):**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_integrity$' --no-tests=error --output-on-failure`.

7. **Step 7 — Multi-process reopen, paused-writer lock-exclusion & 8-way fork CAS races, and full-matrix builds:**
   - Implement `tests/store/test_store_reopen.cpp` (three-phase `fork` + `execv`
     manifest-verified post-exit range reads of packs, nodes, and commits, plus
     persisted-token `advance_ref` and stale-token `lost` checks) and
     `tests/store/test_store_ref_race.cpp` (D26 lock-exclusion assertion: one
     paused-writer child stops at the `after_cas_compare` hook while holding
     `LOCK_EX`, and the parent requires both `flock(LOCK_EX | LOCK_NB)` and
     `flock(LOCK_SH | LOCK_NB)` to fail with `EWOULDBLOCK`; the child sends its
     lock-event log through the result pipe, and the test asserts the event
     indices `acquire_ex < compare_ok < rename_done < release` with no
     `release` between `acquire_ex` and `rename_done`; then 8-process creation and advance stress races with
     post-`fork` store opens, readiness acknowledgements, and simultaneous pipe
     release; all waits use one monotonic deadline), and next to it
     `tests/store/test_store_lineage_hooks.cpp` (the five D28 cases: the D25
     paused-link creation case, the D27(b) data re-check interleaving, the D22
     containment recheck, the D20 durable-open sync counts, and the D21
     read-sync counter with injected failure), keeping `objstore/docs/store-format.md`
     (this document) synchronized with the code.
   - In `objstore/CMakeLists.txt`, append `store_reopen` unconditionally to
     `OBJSTORE_STORE_TESTS` and append `store_ref_race` and
     `store_lineage_hooks` inside the same `if(OBJSTORE_ENABLE_TEST_HOOKS)`
     block, reaching the final `CMakeLists.txt` of section 6.2.
   - **Gate (14 M1 tests with hooks `ON`, 12 with hooks `OFF`; 25 total with
     HDF5, 23 with hooks `OFF`):**
     - Reconfigure `build/hdf5/debug/object-store-vfd-m1` passing
       `-DOBJSTORE_ENABLE_TEST_HOOKS=ON` explicitly, build, and run filtered
       multi-process gates—using a dedicated
       `-R '^store_(ref_race|lineage_hooks)$'` filter with `--no-tests=error`
       so CTest fails if no hook test is registered (the full-suite `14/14`
       count below catches a single missing one):
       ```sh
       cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
             -B build/hdf5/debug/object-store-vfd-m1 \
             -DCMAKE_BUILD_TYPE=Debug \
             -DOBJSTORE_WITH_HDF5=OFF \
             -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
         && cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel \
         && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_reopen$' --no-tests=error --output-on-failure \
         && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_(ref_race|lineage_hooks)$' --no-tests=error --output-on-failure
       ```
     - Reconfigure (passing `-DOBJSTORE_ENABLE_TEST_HOOKS=ON` explicitly on
       every configure command), rebuild, and run the complete CTest suite in
       **both** `build/hdf5/debug/object-store-vfd-m1` (`14/14` M1 tests with
       `--no-tests=error`) and `build/hdf5/debug/object-store-vfd-m1-hdf5`
       (`25/25` tests = `14` M1 plus `11` M0 with `--no-tests=error`;
       `store_ref_race` and `store_lineage_hooks` are registered only when
       `OBJSTORE_ENABLE_TEST_HOOKS=ON`, yielding `12` M1 and `23` total when
       `OFF`), plus verify fresh build-directory `AUTO` configuration (`25/25`
       tests):
       ```sh
       cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
             -B build/hdf5/debug/object-store-vfd-m1 \
             -DCMAKE_BUILD_TYPE=Debug \
             -DOBJSTORE_WITH_HDF5=OFF \
             -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
         && cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel \
         && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 --no-tests=error --output-on-failure

       cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
             -B build/hdf5/debug/object-store-vfd-m1-hdf5 \
             -DCMAKE_BUILD_TYPE=Debug \
             -DOBJSTORE_WITH_HDF5=ON \
             -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
             -DCMAKE_PREFIX_PATH=<hdf5-install> \
         && cmake --build build/hdf5/debug/object-store-vfd-m1-hdf5 --parallel \
         && ctest --test-dir build/hdf5/debug/object-store-vfd-m1-hdf5 --no-tests=error --output-on-failure

       cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
             -B build/hdf5/debug/object-store-vfd-m1-auto \
             -DCMAKE_BUILD_TYPE=Debug \
             -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
             -DCMAKE_PREFIX_PATH=<hdf5-install> \
         && cmake --build build/hdf5/debug/object-store-vfd-m1-auto --parallel \
         && ctest --test-dir build/hdf5/debug/object-store-vfd-m1-auto --no-tests=error --output-on-failure
       ```

8. **Step 8 — Valgrind per-process memory-safety and file-descriptor leak gate:**
   - Configure and build `build/hdf5/debug/object-store-vfd-m1` with
     `-DOBJSTORE_WITH_HDF5=OFF -DOBJSTORE_ENABLE_TEST_HOOKS=ON`, then run all 14
     `test_store_*` executables under `/usr/bin/valgrind`, writing **one log
     file per process (`${VG_DIR}/${bin}/vg.%p.log`)** so parent and child
     reports across `fork` and `execv` (`store_local_refs`, `store_reopen`,
     `store_ref_race`, and `store_lineage_hooks`) never overwrite, collide, or interleave with one another
     (direct invocation is used instead of `ctest -T memcheck` because CTest's
     memcheck handler injects a single non-`%p` `--log-file` per test).
   - Expected per-process Valgrind report counts per executable (**40 reports
     total** across the **14 M1 executables**):
     - `test_store_hash`: **1**
     - `test_store_codec_pack`: **1**
     - `test_store_codec_node`: **1**
     - `test_store_codec_commit`: **1**
     - `test_store_codec_ref`: **1**
     - `test_store_local_immutable`: **1**
     - `test_store_local_refs`: **3** (`1` parent + `2` forked children in the two-process concurrent-create case)
     - `test_store_ref_cas`: **1**
     - `test_store_token_crash`: **1**
     - `test_store_base`: **1**
     - `test_store_integrity`: **1**
     - `test_store_reopen`: **4** (`1` parent + `3` sequential `fork` + `execv` children: `--write`, `--advance`, `--verify`)
     - `test_store_ref_race`: **18** (`1` parent + `1` paused-writer child for the lock-exclusion assertion + `8` creation-race children + `8` advance-race children)
     - `test_store_lineage_hooks`: **5** (`1` parent + `2` children in the D25 paused-link creation case + `2` children in the D27(b) data re-check case)
   - The gate fails explicitly if the log directory cannot be created, if any
     executable exits non-zero, if any executable produces fewer or more
     per-process reports than its expected count above, if the total report
     count is not `40`, or if any report lacks `ERROR SUMMARY: 0 errors` (with
     `--errors-for-leak-kinds=definite,indirect` and `--track-fds=yes`):
     ```sh
     cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
           -B build/hdf5/debug/object-store-vfd-m1 \
           -DCMAKE_BUILD_TYPE=Debug \
           -DOBJSTORE_WITH_HDF5=OFF \
           -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
       && cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel || exit 1

     VG_DIR=build/hdf5/debug/object-store-vfd-m1/valgrind
     if ! rm -rf "${VG_DIR}" || ! mkdir -p "${VG_DIR}"; then
       echo "Failed to create Valgrind log directory ${VG_DIR}" >&2
       exit 1
     fi

     total_reports=0
     for spec in \
         test_store_hash:1 \
         test_store_codec_pack:1 \
         test_store_codec_node:1 \
         test_store_codec_commit:1 \
         test_store_codec_ref:1 \
         test_store_local_immutable:1 \
         test_store_local_refs:3 \
         test_store_ref_cas:1 \
         test_store_token_crash:1 \
         test_store_base:1 \
         test_store_integrity:1 \
         test_store_reopen:4 \
         test_store_ref_race:18 \
         test_store_lineage_hooks:5; do
       bin="${spec%%:*}"
       expected="${spec##*:}"
       bin_dir="${VG_DIR}/${bin}"
       if ! mkdir "${bin_dir}"; then
         echo "Failed to create Valgrind log directory ${bin_dir}" >&2
         exit 1
       fi
       /usr/bin/valgrind \
         --leak-check=full \
         --show-leak-kinds=all \
         --errors-for-leak-kinds=definite,indirect \
         --track-fds=yes \
         --trace-children=yes \
         --error-exitcode=99 \
         --log-file="${bin_dir}/vg.%p.log" \
         "build/hdf5/debug/object-store-vfd-m1/${bin}" || exit 1
       actual=0
       for log in "${bin_dir}"/vg.*.log; do
         [ -f "${log}" ] || continue
         actual=$((actual + 1))
         if [ "$(grep -Fc "ERROR SUMMARY:" "${log}" || true)" -ne 1 ] || \
            ! grep -Fq "ERROR SUMMARY: 0 errors" "${log}"; then
           echo "Valgrind errors or incomplete report in ${log}" >&2
           cat "${log}" >&2
           exit 1
         fi
       done
       if [ "${actual}" -ne "${expected}" ]; then
         echo "Expected ${expected} Valgrind report(s) for ${bin}, found ${actual}" >&2
         exit 1
       fi
       total_reports=$((total_reports + actual))
     done
     if [ "${total_reports}" -ne 40 ]; then
       echo "Expected 40 total Valgrind reports, found ${total_reports}" >&2
       exit 1
     fi
     ```
     *(With Valgrind `--track-fds=yes` and
     `--errors-for-leak-kinds=definite,indirect`, any definite or indirect leak
     and any unclosed non-inherited file descriptor increments `ERROR SUMMARY`
     in that process's `vg.<pid>.log`, and per-executable report-count checks
     ensure a skipped or uninstrumented child process cannot pass silently.)*
   - **Final gate (14 M1 tests; 25 total with HDF5 when hooks are `ON`):**
     - All **40** expected per-process Valgrind reports generated across the
       **14** M1 test executables, each containing `ERROR SUMMARY: 0 errors`
       with 0 definite/indirect memory leaks and 0 leaked file descriptors;
     - Full HDF5-enabled gate configured explicitly with
       `-DCMAKE_BUILD_TYPE=Debug -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON -DCMAKE_PREFIX_PATH=<hdf5-install>`
       passing **`25/25`** CTest tests (`14` M1 plus `11` M0 = `25`, with
       `store_ref_race` and `store_lineage_hooks` registered only when
       `OBJSTORE_ENABLE_TEST_HOOKS=ON`);
     - `git status` clean of untracked build or scratch files.

---

---

## 9. Risks and open questions

1. **`flock(2)` and directory-cache semantics on network filesystems (design-invalidating boundary for `local_store_t`):**
   `local_store_t` relies on `flock(2)` over `<lineage_root>/.lock` plus atomic
   POSIX `link(2)` / `rename(2)` visibility to serialize cross-process `If-Match`
   updates (section 3.4). On local kernel filesystems (`ext4`, `xfs`, `tmpfs`,
   `btrfs`), `flock` and directory dentries are coherent across all local
   processes. On network or parallel filesystems (NFSv3 without coherent lockd,
   NFS mounts with `-o nolock` or cached negative dentries, CIFS, or misconfigured
   Lustre/GPFS mounts), `flock` may serialize only on the local client node or
   fail altogether, which would allow split-brain `If-Match` winners across hosts.
   `local_store_t` is therefore scoped strictly to single-host local POSIX
   storage (`poc/CHARTER.md:54-56,132-141`); multi-host shared storage belongs
   exclusively to M7 qualified object-store backends (`poc/CHARTER.md:198`).
2. **Filesystem inode reuse after deletion (and why token non-reusability still holds):**
   Local POSIX filesystems aggressively recycle unlinked inode numbers once no
   open file descriptor references them. In `local_store_t`, inode reuse cannot
   cause a conditional token `E` to repeat for two independent reasons:
   - First, the externally visible version token `E` (`"v"` + 16 hex digits) is
     formatted solely from the persisted 64-bit monotonic counter in
     `<lineage_root>/.meta/token_seq`, **never** from `st_ino`. Even if a future
     update reuses an inode number seen two updates earlier, `allocate_next_token()`
     assigns a strictly larger sequence number (`seq_k > seq_0`).
   - Second, `ref_inode` inside `.meta/tokens/<branch>` is used only to detect
     whether a previous writer crashed *between* `rename(tmp_body, "refs/<branch>")`
     and updating `.meta/tokens/<branch>`. Because `tmp_body` is allocated in `.tmp/` *while the
     old `refs/<branch>` still occupies its inode*, `tmp_ino != old_ino` holds
     at the moment of `rename`, so `read_or_repair_tok` deterministically
     detects the mismatch and mints a fresh sequence number.
3. **CRC-32C is non-cryptographic (whole-object SHA-256 vs ranged page reads):**
   Castagnoli CRC-32C detects random bit flips, torn writes, and offset shifts,
   but it has a $2^{-32}$ collision space under random noise and offers zero
   resistance to intentional second-preimage edits. Whole-object reads
   (`read_pack`, `read_node`, `read_commit`) and `put_immutable` receipts verify
   256-bit SHA-256 against `<id>`, whereas `read_pack_page` deliberately checks
   only the 64-byte pack header, stored object length, and target page $k$'s
   CRC-32C so ranged reads stay $O(S)$ (`sections/design.tex:196-198`). Whether
   a production format should replace or augment the trailing CRC-32C table with
   a Merkle tree or truncated cryptographic MAC per page remains an open
   post-experiment question (`sections/evaluation.tex:120-123`).
4. **Unversioned local base paths (`supports_external_versions == false`):**
   Because POSIX directories cannot pin a historical file version at a mutable
   path (`sections/design.tex:143-146`), `read_base_range` catches external base
   deletion (`not_found`) and truncation or growth (`meta.size != binding.size` ->
   `short_object` / `corrupt`) on every call, but an external process overwriting
   bytes *in place* without changing the file size goes undetected under the
   default `base_verify_t::off` policy (or when a commit omitted `base_digest`).
   With verification on and a recorded digest, `local_store_t` hashes the whole
   base on every read and returns only bytes from that verified stream
   (section 5.3), so a same-size overwrite is detected, at the cost of reading
   the whole base per call. Callers on local disk
   must treat pinned base `.h5` files as read-only operational inputs
   (`sections/publication.tex:259-263`).
5. **Metadata amplification on 32-byte pages (`page_log2 = 5`):**
   At the 32-byte page size used by the public Onion v1 test fixture
   (`poc/CHARTER.md:159-162,195`), the 4-byte trailing CRC-32C entry adds
   `12.5%` space overhead to native packs (versus `0.098%` at 4 KiB pages), a
   16 MiB pack holds up to `466,032` pages (`~1.78 MiB` of CRC entries), and a
   `12,320`-byte radix leaf (`48` B/slot) addresses only `8 KiB` of logical
   bytes (`1.5x` index-to-payload size). This is benign for small M4
   compatibility fixtures, while native lineages use `S = 4096` B (`12.03 KiB`
   leaf per `1 MiB` span, and `48` B per `1 MiB` under M6 adaptive extents).
6. **`.tmp/` space leak after crashes (deferred to garbage collection):**
   Normal error paths always `unlink` staged `<lineage_root>/.tmp/tmp.<pid>.<seq>`
   files before returning, and readers never consult `.tmp/`, so crash leftovers
   in `.tmp/` never affect read integrity, lineage creation, or CAS correctness.
   However, a hard crash (`SIGKILL` or power loss) during staging leaves
   temporary files that were not unlinked; they remain named in `.tmp/`,
   leaking disk space. M1 performs **no** automatic
   cleanup of `.tmp/`—in particular, sweeping `.tmp/` during `local_store_t::open`
   would race with a concurrent process executing `put_immutable`, which stages
   into `.tmp/` without acquiring `.lock`. Reaping quiescent `.tmp/` leftovers is
   therefore deferred to garbage collection (out of scope for M1;
   `poc/CHARTER.md:177-178`).
7. **Directory sync cost on immutable reads (D21):**
   Every successful `stat_immutable`, `get_immutable`, and
   `get_immutable_range` call costs one directory `fsync` of the object's kind
   directory; batching these syncs is a later optimization that must not weaken
   the rule.

---

## 10. Appendix: choices where the RFC and charter are silent

### 10.1 Object encodings (section 4)
#### Choices where the RFC and charter are silent

1. **Pack payload ceiling (`256 MiB`, `page_count <= 2^{28 - page_log2}`) and
   default writer target (`16 MiB`, `poc/CHARTER.md:159-160`):** Bounds memory and prevents integer overflow
   in `64 + page_count * (S + 4)` while permitting large multi-megabyte packs.
2. **Binary 32-byte `sha256_t` references inside nodes and commits:** Store keys
   are 64-char lowercase hex strings (`poc/CHARTER.md:170-171`), which would blow
   past 48 bytes per slot if stored as ASCII; binary `sha256_t` maps 1-to-1 with
   `[0-9a-f]{64}` via `format_hex64` / `parse_hex64`.
3. **32-byte node header and 48-byte aligned slot layout (`1 B kind + 7 B zero
   padding + 32 B id + 8 B offset`):** Naturally aligns `uint64_t byte_offset`,
   matches `sections/design.tex:342` (`48 B/slot`), and reserves 7 tag-adjacent
   bytes per slot for M4 external pack table indices / M6 extent metadata.
4. **Canonical empty map (`height = 0`, `root_node_id = 0^32`) and unconditional
   rejection of all-empty nodes:** Avoids dual representations of an empty map,
   saves an immutable node write on base-only commits, and makes `decode_node`
   context-free.
5. **176-byte commit fixed header with `var_section_bytes`, `header_crc32c`, and
   trailing `commit_crc32c`:** Checks expected total size before variable
   string parsing (cleanly separating `short_object` from `corrupt`) and makes
   standalone `decode_commit(bytes)` detect bit flips in variable strings even
   without an external commit ID.
6. **Variable string bounds:** `branch` `1..255` B, `base_key` `1..4096` B (matching
   section 2.3 validators), `base_version` `0..1024` B, and `provenance`
   `0..4096` B (UTF-8 without NUL).

#### Tensions and edge cases noted

1. **40-byte versus 48-byte node slots:** A `page` slot payload of
   `(32-byte pack_id + 8-byte uint64 byte_offset)` already occupies **40 bytes
   before the 1-byte `kind` discriminator**, so a tagged fixed-width slot cannot
   fit in 40 bytes without unaligned packing (`41` B). Padding to **48 bytes**
   resolves this and aligns identically with the RFC's `48 B/slot` sizing figure
   (`sections/design.tex:342`).
2. **Range-read count and truncation visibility on single-page pack verification:**
   Validating an already-fetched page takes 2 metadata range reads (`[0, 64)` and
   `[64 + N*S + 4*k, +4)`), whereas *reading and validating* an uncached interior
   page $k > 0$ from cold state takes **3** range reads (header, payload, CRC
   entry), dropping to **2** once the immutable 64-byte pack header is cached per
   `pack_id`. Furthermore, for $k < N - 1$, reading entry $k$'s CRC alone does
   not detect truncation of later CRC entries `(k + 1 .. N - 1)` or excess
   trailing bytes after entry $N - 1$; pairing the cached header check with
   `stat_immutable` (`meta.size == 64 + N * (S + 4)`) closes that gap.
3. **Tree `height = 8` versus `uint64_t` logical byte offsets:** At fan-out `256`
   ($2^8$), `height = 8` addresses $256^8 = 2^{64}$ pages, which exceeds
   `uint64_t` byte offsets ($2^{64}$ bytes $= 2^{59}$ pages at $S = 32\,\text{B}$,
   so `height = 8` is needed for $S = 32\,\text{B}$ above $2^{56}$ pages, but
   root `level = 7` slots above `(1 << (64 - page_log2 - 56)) - 1` exceed
   64-bit byte offsets). M1 `decode_node` remains page-size-agnostic and accepts
   `level <= 7`, while M2 logical traversal bounds page indices to
   `page_idx < (1ULL << (64 - page_log2))`.
4. **Unversioned POSIX base pinning versus `sections/design.tex:143-146`:** The
   RFC notes that a base binding requires byte size plus *"an immutable key or an
   exact retained version"* because *"a digest alone cannot pin a mutable path"*.
   On unversioned POSIX directories (`local_store_t`, where
   `supports_external_versions == false`), `base_version` is empty (`""`), so path
   immutability of `<external_root>/<base_key>` is an external operational
   invariant checked by byte size (`meta.size == base_size`) on every base read
   and by `base_digest` only when optional verification is enabled; commits carrying
   a non-empty `base_version` decode cleanly (`decode_commit` succeeds) and fail
   with `errc_t::unsupported` at `local_store_t` base-access time (section 3.1).

### 10.2 Typed I/O, build and tests (sections 5 to 7)

1. **Staging span-based ranged reads (`read_pack_page`, `read_base_range`) through internal scratch buffers:** Ensures caller output spans remain byte-for-byte untouched whenever a range, size, CRC-32C, or SHA-256 check fails.
2. **Base-size mismatch classification (`actual < bound` -> `short_object`, `actual > bound` -> `corrupt`):** Mirrors native checked total-length classification (section 4) and runs via `stat_external` on *every* `read_base_range` call even when `base_verify_state_t` caches a prior SHA-256 pass.
3. **`base_verify_t::on` when no `base_digest` is recorded in the commit (`!binding.sha256.has_value()`):** Enforces `stat_external` `size == binding.size` and range bounds, skips the full-object SHA-256 scan without error, and leaves `digest_verified = false` so global `verify = on` sessions remain compatible with valid digest-less base bindings (`sections/publication.tex:264-265`).
4. **Single-stream SHA-256 base verification:** With `base_verify_t::on` and a recorded digest, `read_base_range` streams the whole base in `256 KiB` chunks, hashes it, and copies the requested range from the same stream only if the digest matches. The result is reused across calls only on a backend with immutable snapshots (`supports_external_versions` and a non-empty `version`); `local_store_t` verifies on every call.
5. **Typed `create_ref` / `advance_ref` returning `write_ref_result_t` (carrying `attempted_head` alongside `cas_outcome_t`):** Avoids double-wrapping four-state CAS outcomes in `result_t` and exposes the exact minted `(C, g, i)` needed by M5 intent-journal recording and race tests, while re-drawing `g` if `g == prior.head.generation`.
6. **Optional `pack_header_cache_t *` on `read_pack_page`:** Defaults to `nullptr`. A session may cache the decoded `pack_header_t` per immutable `pack_id`, which saves the 64-byte header read; the stored pack size is still checked on every call (section 5.3).
7. **`OBJSTORE_WITH_HDF5` tri-state cache string (`AUTO` default, `ON`, `OFF`):** Preserves zero-flag compatibility with M0 `-DCMAKE_PREFIX_PATH=<hdf5-install>` builds while supporting explicit HDF5-free M1 builds (`-DOBJSTORE_WITH_HDF5=OFF`) and strict CI gating (`-DOBJSTORE_WITH_HDF5=ON`).

### 10.3 Local directory backend (section 3)

1. **Atomic lineage creation via no-replace `link(2)` of `.meta/token_seq`
   (mirroring S3 `If-None-Match: *`):**
   Making a local lineage exist at the single no-replace `link(staged, ".meta/token_seq")`
   commit point—with idempotent lock-free layout directory creation beforehand
   and no advisory lock during creation—is the same create-if-absent commit point
   that `If-None-Match: *` provides on S3, where the first conditional ref write
   creates the lineage and no lock exists. The local `.meta/token_seq` counter
   file exists solely because local POSIX files lack permanently non-reusable
   version tokens; on S3, the object `ETag` (paired with a ref payload that
   always carries a fresh generation `g`) plays that role directly.
2. **Every successful open makes the lineage durable (D20):** `open` calls
   `make_lineage_durable()` on every success path, not only on the creator
   path, because an opener that finds the counter may write objects or refs
   before the creator has synced the counter and lineage directory entries.
3. **One kind-directory sync per immutable read call (D21):** Another process
   may link an object after an earlier directory sync, so the backend syncs the
   kind directory on every successful immutable read call.


## Compact leaf read contract (experimental extension)

For a native page mapped by a compact leaf, the reader uses the dictionary
entry from that exact mapping after it verifies the node digest and decodes
its geometry. The entry binds the pack ID, page size, page count and complete
little-endian CRC-32C table. Two compact entries encountered for the same pack
in one session must agree on geometry and table digest, even after node eviction.
A conventional mapping still uses the physical pack header and checksum table.
Neither source supplies cache entries for the other, even for the same pack ID.

A cold compact run reads only the requested payload range. It checks alignment,
page bounds and the exact object length `64 + page_count * (page_size + 4)`
by fresh stat or a checked range response. It verifies every fetched page,
including speculative pages, against the entry at its physical ordinal before
admission. Errors never trigger a retry with conventional metadata or base data.
A warm hit requires the same verification source and valid bounds. It checks
size again unless the reader explicitly enables validation reuse, which cannot
detect later deletion or truncation. Compact slices do not inspect the physical
header or trailer or verify the whole pack digest. Full pack reads still do.
