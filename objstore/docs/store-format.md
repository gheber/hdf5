# Milestone M1 Specification: Local Object Store and Experimental Object Formats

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
5. **Read-time integrity ordering:** Enforce per-class byte-size ceilings
   (`corrupt`) before allocating full-object buffers, and check existence
   (`not_found`) before authenticated byte-length bounds (`short_object`) and
   before content digests or field invariants (`corrupt`) so oversized objects
   cannot exhaust memory and truncated objects are never misclassified as hash
   mismatches.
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
    // size against max_size. Fails with not_found if absent, corrupt if stored
    // size > max_size (before allocating or reading), short_object on concurrent
    // truncation during read, or io_error.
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
    // refs/<branch>. Never retries automatically (`sections/publication.tex:156,203`).
    virtual put_ref_result_t put_ref(std::string_view           branch,
                                     std::span<const std::byte> body,
                                     const ref_condition_t     &cond) = 0;
};

} // namespace objstore
```

To prevent oversized or sparse corrupt files from triggering unbounded memory
allocation, whole-object readers reject any stored object larger than its M1
class maximum with `errc_t::corrupt` **before** allocating a buffer or reading
payload bytes:

- **Pack (`packs/<id>`):** `301,989,952` B (`64 + 8,388,608 * (32 + 4)`).
- **Node (`nodes/<id>`):** `12,320` B (`32 + 256 * 48`).
- **Commit (`commits/<id>`):** `9,659` B (`176 + 9,479 + 4`).
- **Ref body (`refs/<branch>`):** `80` B.

The backend exposes the raw stored byte length first through `stat_immutable`
(without applying a ceiling) and enforces the caller-supplied `max_size` ceiling
inside `get_immutable(kind, id, max_size)` before allocation. Because refs have
a single fixed class maximum (`80` B) and no separate `stat_ref` call, `get_ref`
(and pre-CAS ref inspection in `put_ref`) rejects any stored `refs/<branch>`
larger than `80` B with `errc_t::corrupt` before allocating or reading it.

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
  .tmp/                     # Same-filesystem staging files for atomic link/rename
    tmp.<pid>.<seq>         # Unlinked before return on all error paths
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

1. **Validate required, disjoint roots:**
   - Require `!cfg.lineage_root.empty()` and `!cfg.external_root.empty()`; if
     either is empty, return `errc_t::invalid_argument` (there is no default for
     `external_root`).
   - Probe `cfg.lineage_root` with `lstat`: if it exists and is not a real
     directory (`!S_ISDIR(st.st_mode)`, including any symlink `S_ISLNK`), return
     `errc_t::io_error`; if `lstat` fails with an `errno` other than `ENOENT`,
     return `errc_t::io_error`.
   - Resolve canonical paths (`std::filesystem::weakly_canonical`) for
     `cfg.lineage_root` and `cfg.external_root` (returning `errc_t::io_error` on
     OS resolution errors) and compare path components: if the two canonical
     paths are equal, if `lineage_root` lies inside `external_root`, or if
     `external_root` lies inside `lineage_root`, return
     `errc_t::invalid_argument`.
2. **Distinguish new lineage creation from existing lineage open:**
   - If `<lineage_root>` does not exist (`ENOENT`) and `!cfg.create_if_missing`,
     return `errc_t::not_found`.
   - `<lineage_root>` is treated as a **new lineage** iff
     `cfg.create_if_missing == true` and `<lineage_root>` either does not exist
     (`ENOENT`) or is an existing empty real directory (containing no entries
     other than `.` and `..`). Otherwise `<lineage_root>` is an **existing
     lineage**.
3. **New lineage initialization:**
   - If `<lineage_root>` was absent, create it with `mkdir(..., 0755)`
     (returning `errc_t::io_error` if its parent directory does not exist or
     `mkdir` fails).
   - Create subdirectories `packs`, `nodes`, `commits`, `refs`, `.tmp`, `.meta`,
     and `.meta/tokens` with mode `0755` (verifying any pre-existing check fails
     with `errc_t::io_error` if not a real directory).
   - Open `<lineage_root>/.lock` with
     `O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC` (mode `0644`) and verify
     `S_ISREG(st.st_mode)` via `fstat`. `<lineage_root>/.lock` is never unlinked
     or replaced, guaranteeing that all processes lock the same inode.
   - Durably write `<lineage_root>/.meta/token_seq` with `magic = "H5OSSEQ1"`,
     `last_seq = 0`, and `crc32c` via `stage_temp_file` in `.tmp/` (`write` +
     `fsync` + `close`) and `rename` into `<lineage_root>/.meta/token_seq`.
   - Call `fsync_dir` on `<lineage_root>/.meta` (persisting both `.meta/tokens`
     and `.meta/token_seq`), call `fsync_dir` on `<lineage_root>` (persisting
     `.lock` and all top-level layout subdirectories), and call `fsync_dir` on
     `<lineage_root>`'s parent directory before returning.
4. **Existing lineage verification:**
   - Check every layout directory entry (`<lineage_root>`, `.meta`,
     `.meta/tokens`, `packs`, `nodes`, `commits`, `refs`, `.tmp`) without
     following symlinks (`lstat` or `open` with
     `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` + `fstat`):
     - If `.meta` or `.meta/tokens` (or any other required layout directory) is
       absent (`ENOENT`), return `errc_t::corrupt`.
     - If any existing layout entry is a symlink (`S_ISLNK` / `ELOOP` /
       `ENOTDIR`), is not a directory (`!S_ISDIR`), or resides on a different
       filesystem device (`st_dev`) from `<lineage_root>`, return
       `errc_t::io_error`.
   - Open `<lineage_root>/.lock` with
     `O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC` (mode `0644`) and verify
     `S_ISREG(st.st_mode)` via `fstat` (`errc_t::io_error` if symlink or
     non-regular).
   - Read and validate `<lineage_root>/.meta/token_seq` (opened with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`, verified `S_ISREG` via
     `fstat`): if `.meta/token_seq` is absent (`ENOENT`), if its size is not
     `20` bytes, or if its `"H5OSSEQ1"` magic or CRC-32C fails validation,
     close `lock_fd_` and return `errc_t::corrupt` (if `.meta/token_seq` is a
     symlink/non-regular file or an OS read error occurs, return
     `errc_t::io_error`). The token counter is **never** re-initialized for an
     existing lineage.

### 3.2 `fsync`, atomic staging, and `errno` mapping discipline

To ensure correctness across process exit, crashes, and concurrent readers
without ever exposing partially written or non-durable objects:

1. **Saving `errno` before cleanup:** Immediately after any failing POSIX call,
   capture `const int saved_errno = errno;` before invoking cleanup calls such
   as `close(2)`, `unlink(2)`, or `flock(..., LOCK_UN)`, so cleanup syscalls
   cannot overwrite the originating `errno`. Retry `EINTR` loops on `read`,
   `pread`, `write`, and `flock` before classifying failure; never retry
   `close(2)` after `EINTR` on POSIX/Linux because the file descriptor is
   already closed.
2. **Staging helper (`stage_temp_file`):** Generate a unique path
   `<lineage_root>/.tmp/tmp.<pid>.<atomic_counter>`, open with
   `O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC` (mode `0644`, masked
   by `umask`; retry with the next counter on `EEXIST`), write all bytes in a
   loop handling `EINTR` and short `write(2)` calls, call `fsync(fd)`, and check
   `close(fd) == 0`. On any error, capture `saved_errno`, close `fd` if still
   open, `unlink` the temporary path, and map `saved_errno` per the table below
   (`errc_t::io_error`). All subdirectories under `<lineage_root>` must reside
   on the same local POSIX filesystem (verified on `open`); if a subsequent
   `link(2)` or `rename(2)` nevertheless fails with `EXDEV` (for example, due to
   a mount added after `open`), it is handled deterministically per the `errno`
   mapping table below (`errc_t::io_error` for `put_immutable` and metadata
   updates; `{cas_outcome_t::failed_pre_cas, errc_t::io_error}` for `put_ref`
   `rename`; `{cas_outcome_t::unknown, errc_t::uncertain}` for `put_ref` `link`).
3. **Directory sync helper (`fsync_dir`):** Open the target directory with
   `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC`, invoke `fsync(dir_fd)`,
   and check `close(dir_fd) == 0` (capturing `saved_errno` before closing on
   `fsync` failure). Call `fsync_dir` after every directory-mutating `mkdir`,
   `link(2)`, or `rename(2)`, as well as on idempotent `put_immutable` hits and
   ref recovery barriers. An `fsync_dir` failure returns `errc_t::io_error`
   everywhere except after the `put_ref` commit point (`link == 0` or
   `rename == 0` on `refs/<branch>`), where `refs/<branch>` is already visible
   in the filesystem namespace and `put_ref` must return
   `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}` (section 3.4).
4. **Authoritative `errno`-to-`errc_t` mapping:** All `local_store_t` operations
   classify captured `saved_errno` values according to one table:

   | Syscall site / operation | `saved_errno` / condition | Mapped result |
   | --- | --- | --- |
   | `open` probing `<lineage_root>` with `create_if_missing == false` | `ENOENT` | `errc_t::not_found` |
   | `open` (existing lineage) or ref operations probing `.meta`, `.meta/tokens`, `.meta/token_seq`, or required layout directories | `ENOENT` | `errc_t::corrupt` (`{failed_pre_cas, corrupt}` in `put_ref`) |
   | Read/stat `open` or `openat` of `<kind>/<id>`, `refs/<branch>`, `.meta/tokens/<branch>`, or `<external_root>/<key>` components | `ENOENT` | `errc_t::not_found` (`If-Match` missing ref maps to `{lost, precondition_failed}`; missing `.meta/tokens/<branch>` triggers token repair under `LOCK_EX`) |
   | Any `open` / `openat` / `lstat` / `fstat` encountering a symlink, non-directory traversal component, non-regular target file, negative `st_size`, or mismatched `st_dev` | `ELOOP`, `ENOTDIR` (including intermediate symlinks opened with `O_DIRECTORY \| O_NOFOLLOW` on Linux), `!S_ISDIR`, `!S_ISREG`, `st_size < 0`, or cross-device layout subdir | `errc_t::io_error` (`{failed_pre_cas, io_error}` in `put_ref`) |
   | `stage_temp_file` `open` (`O_CREAT \| O_EXCL`) | `EEXIST` | Retry with next atomic temp counter |
   | `put_immutable` `link(tmp, target)` | `EEXIST` | Compare existing file bytes: `ok` (`created = false`) after `fsync(fd)` + `fsync_dir` if identical; `errc_t::conflict` if length or bytes differ |
   | `put_immutable` `link(tmp, target)` | Any `errno != EEXIST` (including `EXDEV`, `ENOSPC`, `EROFS`, `EACCES`, `EIO`) | `errc_t::io_error` |
   | `put_ref` (`If-None-Match: *`) `link(tmp_body, "refs/<branch>")` | `EEXIST` | `{cas_outcome_t::lost, errc_t::precondition_failed}` |
   | `put_ref` (`If-None-Match: *`) `link(tmp_body, "refs/<branch>")` | Any `errno != EEXIST` | `{cas_outcome_t::unknown, errc_t::uncertain}` |
   | `put_ref` (`If-Match`) `rename(tmp_body, "refs/<branch>")` | `EACCES`, `EPERM`, `ENOENT`, `ENOTDIR`, `EINVAL`, `EROFS`, `EXDEV`, `ENAMETOOLONG`, `ENOSPC`, `EDQUOT`, `EBUSY` | `{cas_outcome_t::failed_pre_cas, errc_t::io_error}` (proves `refs/<branch>` was not replaced) |
   | `put_ref` (`If-Match`) `rename(tmp_body, "refs/<branch>")` | Any other `errno` (e.g., `EIO`, `ENOMEM`) | `{cas_outcome_t::unknown, errc_t::uncertain}` (ambiguous commit outcome) |
   | Post-commit ref persistence (`fsync_dir("refs")`, `.meta/tokens/<branch>` stage/`rename`, `fsync_dir(".meta/tokens")`) after `link == 0` or `rename == 0` on `refs/<branch>` | Any `errno` | `{cas_outcome_t::unknown, errc_t::uncertain}` |
   | All other OS / filesystem calls (`mkdir`, `write`, `read`, `pread`, `fsync`, `fsync_dir`, `close`, `flock`, `.meta/token_seq` stage/`rename`, pre-commit token repair) | Any non-`EINTR` `errno` | `errc_t::io_error` (`{failed_pre_cas, io_error}` before `put_ref` commit point) |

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
     `<lineage_root>/<kind_dir>` (propagating `errc_t::io_error` on failure),
     and return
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
       `<lineage_root>/<kind_dir>` (returning `errc_t::io_error` if either sync
       fails) before returning idempotent success with `created = false`,
       `size = data.size()`, and `sha256 = *digest`.
     - **Different bytes (or different length, including early EOF on read):**
       Close `fd`, leave the existing file untouched, and return
       `errc_t::conflict`.
   - **Any other `link` failure (`saved_errno != EEXIST`):** Return
     `errc_t::io_error`.

#### `stat_immutable`, `get_immutable`, and `get_immutable_range`

All native immutable read and metadata calls resolve `<target_path>` =
`<lineage_root>/<kind_dir>/<id>` without taking `flock`:

1. **`stat_immutable(kind, id)`:**
   - Validate `validate_object_id(id)` (`errc_t::invalid_argument`).
   - Open `<target_path>` with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`
     (`ENOENT` -> `errc_t::not_found`; any other `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)` and close `fd`: if `fstat != 0`,
     `!S_ISREG(st.st_mode)`, or `st.st_size < 0`, return `errc_t::io_error`.
   - Return `object_meta_t{ .size = static_cast<std::uint64_t>(st.st_size), .version = "" }`.
2. **`get_immutable(kind, id, max_size)`:**
   - Validate `validate_object_id(id)` (`errc_t::invalid_argument`).
   - Open `<target_path>` with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`
     (`ENOENT` -> `errc_t::not_found`; any other `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)`: if `fstat != 0`, `!S_ISREG(st.st_mode)`, or
     `st.st_size < 0`, close `fd` and return `errc_t::io_error`. Let
     `file_size = static_cast<std::uint64_t>(st.st_size)`.
   - **Size ceiling check before allocation:** If `file_size > max_size`, close
     `fd` and return `errc_t::corrupt` without allocating a buffer or reading
     the file (section 2.3). If `file_size > std::numeric_limits<std::size_t>::max()`,
     close `fd` and return `errc_t::io_error`.
   - Allocate `std::vector<std::byte> buf(static_cast<std::size_t>(file_size))`
     and read `file_size` bytes via a `pread(2)` loop advancing `done` from `0`
     and retrying on `EINTR`:
     - If `pread` returns `0` before `done == file_size` (concurrent truncation
       after `fstat`), close `fd` and return `errc_t::short_object`.
     - If `pread` returns `< 0` (non-`EINTR`), capture `saved_errno`, close
       `fd`, and return `errc_t::io_error`.
   - Close `fd` and return `buf`.
3. **`get_immutable_range(kind, id, offset, out)`:**
   - Validate `validate_object_id(id)` (`errc_t::invalid_argument`).
   - Check arithmetic bounds: if `out.size() > UINT64_MAX - offset` or
     `offset + out.size() > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())`,
     return `errc_t::invalid_argument`.
   - Open `<target_path>` with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`
     (`ENOENT` -> `errc_t::not_found`; any other `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)`: if `fstat != 0`, `!S_ISREG(st.st_mode)`, or
     `st.st_size < 0`, close `fd` and return `errc_t::io_error`. Let
     `file_size = static_cast<std::uint64_t>(st.st_size)`.
   - Enforce exact range bounds (`not_found` checked before `short_object`): if
     `offset > file_size` or `out.size() > file_size - offset`, close `fd` and
     return `errc_t::short_object`. (When `out.empty()` and
     `offset <= file_size`, close `fd` and return `result_t<void>{}`.)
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
  | `8` | `8` | `uint64_t` | `last_seq` | `0` on a newly created lineage; highest issued sequence number (`>= 1`) thereafter |
  | `16` | `4` | `uint32_t` | `crc32c` | CRC-32C of bytes `0..15` |

  Token `seq` (`uint64_t`, `seq >= 1`) formats as the 17-character ASCII string
  `"v"` + 16 lowercase hex digits, e.g., `"v0000000000000001"`. Sequence `0` is
  stored as the initial counter state at lineage creation (section 3.1) and is
  never issued as a ref token.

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
**no `LOCK_SH` fast path**, because every ref operation executes a recovery
barrier before reading, creating, or repairing a ref binding:

1. **`read_token_seq()` and `allocate_next_token()` (caller holds `ref_mu_` + `LOCK_EX`):**
   - Verify `<lineage_root>/.meta` exists as a real directory (`ENOENT` ->
     `errc_t::corrupt`; symlink/non-directory -> `errc_t::io_error`) and open
     `<lineage_root>/.meta/token_seq` with
     `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`. If `.meta/token_seq` is
     absent (`ENOENT`), return `errc_t::corrupt` — the counter is never
     re-initialized. If `!S_ISREG(st.st_mode)` or an OS read error occurs,
     return `errc_t::io_error`.
   - Read and validate the 20-byte `"H5OSSEQ1"` record: if byte length `!= 20`,
     `magic != "H5OSSEQ1"`, or `crc32c` mismatches, return `errc_t::corrupt`.
     `read_token_seq()` returns `last_seq`.
   - `allocate_next_token()` reads `prev = read_token_seq()`, fails with
     `errc_t::io_error` if `prev == UINT64_MAX`, sets `next = prev + 1`
     (`next >= 1`), stages the 20-byte `"H5OSSEQ1"` record (`last_seq = next`)
     into `.tmp/` via `stage_temp_file`, `rename`s it over `.meta/token_seq`,
     calls `fsync_dir(".meta")`, and returns `next`.
2. **Recovery barrier and token resolution helper (`ref_recovery_barrier` and `read_or_repair_tok`, caller holds `ref_mu_` + `LOCK_EX`):**
   - **`ref_recovery_barrier(branch)`:**
     1. Check that `.meta` and `.meta/tokens` exist as real directories
        (`ENOENT` -> `errc_t::corrupt`; symlink/non-directory ->
        `errc_t::io_error`) and call `last_seq = read_token_seq()` (propagating
        `errc_t::corrupt` or `errc_t::io_error`), so an absent `.meta` or
        `.meta/token_seq` fails with `errc_t::corrupt` on every ref operation.
     2. Open `<lineage_root>/refs/<branch>` with
        `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`:
        - If opened: call `fstat(fd, &st)` (`!S_ISREG(st.st_mode)` or
          `st.st_size < 0` -> close `fd` and return `errc_t::io_error`) and call
          `fsync(fd)` on the ref file (on failure, capture `saved_errno`, close
          `fd`, and return `errc_t::io_error`).
        - If `open` fails with `ENOENT`: record that `refs/<branch>` is absent
          and continue the barrier.
        - Any other `open` failure (including `ELOOP`): return
          `errc_t::io_error`.
     3. Call `fsync_dir("refs")` and `fsync_dir(".meta/tokens")`. If either
        directory sync fails, close `fd` (if open) and return
        `errc_t::io_error` (`get_ref` returns `errc_t::io_error`; `put_ref`
        returns `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`).
   - **`read_or_repair_tok(branch, fd, st, last_seq)`** (invoked when the
     barrier found `refs/<branch>` present):
     1. Enforce the 80-byte ref class ceiling before allocation (section 2.3):
        if `static_cast<std::uint64_t>(st.st_size) > 80`, close `fd` and return
        `errc_t::corrupt`.
     2. Read all `st.st_size` bytes from `fd` into `body` (`pread` loop retrying
        on `EINTR`; early EOF -> `errc_t::short_object`; OS error ->
        `errc_t::io_error`), close `fd`, and compute `digest = sha256(body)`
        (propagating `errc_t::io_error` if OpenSSL fails).
     3. Open `<lineage_root>/.meta/tokens/<branch>` with
        `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`:
        - **Present:** `fstat` (`!S_ISREG(tok_st.st_mode)` -> `errc_t::io_error`),
          read, and validate the 60-byte `"H5OSTOK1"` record:
          - If `tok_st.st_size != 60`, `magic != "H5OSTOK1"`, `crc32c`
            mismatches, `rec.token_seq == 0`, or `rec.token_seq > last_seq`,
            return `errc_t::corrupt`. A **malformed** token record cannot arise
            from an interrupted atomic `stage_temp_file` + `rename` and is never
            repaired.
          - If `rec.ref_inode == uint64_t(st.st_ino)`: return
            `(body, format_token(rec.token_seq))` when
            `rec.body_sha256 == *digest`, or return `errc_t::corrupt` if
            `rec.body_sha256 != *digest` (in-place mutation of `refs/<branch>`).
          - If `rec.ref_inode != uint64_t(st.st_ino)`: the record is a
            structurally valid **stale** binding from the previous ref inode
            (possible only when a prior `If-Match` writer crashed after
            atomically `rename`-replacing `refs/<branch>` and before replacing
            `.meta/tokens/<branch>`). Proceed to repair below.
        - **Missing (`ENOENT`):** Possible when a prior writer crashed after
          linking `refs/<branch>` and before installing `.meta/tokens/<branch>`.
          Proceed to repair below.
        - **Any other `open` error (e.g., `ELOOP`, `EACCES`, `EIO`):** Return
          `errc_t::io_error`.
     4. **Repair missing or valid-stale binding:** Mint
        `seq = allocate_next_token()`, stage the 60-byte `"H5OSTOK1"` record
        with `(seq, uint64_t(st.st_ino), *digest)` via `stage_temp_file` in
        `.tmp/`, `rename` over `<lineage_root>/.meta/tokens/<branch>`, call
        `fsync_dir(".meta/tokens")`, and return `(body, format_token(seq))`.
        Because `tmp_body` and the old `refs/<branch>` coexisted before
        `rename`, `st.st_ino` always changes on atomic replacement even if
        identical ref bytes were written back.
3. **`get_ref(branch)`:**
   - Validate `validate_branch_name(branch)` (`errc_t::invalid_argument`).
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`;
     `errc_t::io_error` on lock failure).
   - Run `ref_recovery_barrier(branch)` (propagating `errc_t::corrupt` or
     `errc_t::io_error` after releasing locks).
   - If `refs/<branch>` is absent (`ENOENT`), release locks and return
     `errc_t::not_found`.
   - Otherwise invoke `read_or_repair_tok`, release locks, and return
     `ref_object_t{body, token}` (or propagate `corrupt` / `short_object` /
     `io_error`).
4. **`put_ref(branch, body, if_none_match_star_t)` (creation):**
   - Validate `validate_branch_name(branch)`; if invalid or if `body.empty()`,
     return `{cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, "", ...}`
     before touching disk.
   - Compute `digest = sha256(body)`; if OpenSSL fails, return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Stage `body` into `tmp_body` in `.tmp/` via `stage_temp_file` (`write` +
     `fsync` + `close`), recording `tmp_ino = uint64_t(st.st_ino)` via `fstat`
     before `close`. On staging failure, return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`; on
     failure, `unlink(tmp_body)` and return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`).
   - Run `ref_recovery_barrier(branch)`:
     - On failure (`errc_t::corrupt` when `.meta`, `.meta/tokens`, or
       `.meta/token_seq` is absent/invalid; `errc_t::io_error` when a barrier
       open or sync fails), `unlink(tmp_body)`, release locks, and return
       `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
     - If the barrier found `refs/<branch>` already present, close the opened
       ref descriptor, `unlink(tmp_body)`, release locks, and return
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
     I/O error during `fsync_dir("refs")`, `.meta/tokens/<branch>` staging or
     renaming, or `fsync_dir(".meta/tokens")` must therefore release locks and
     return `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}` rather than
     `failed_pre_cas`. If the writer crashes or encounters an error after `link`
     succeeds and before `.meta/tokens/<branch>` is durably installed, and
     `refs/<branch>` survives on disk (guaranteed once `fsync_dir("refs")`
     completes), `refs/<branch>` exists with `.meta/tokens/<branch>` missing; a
     subsequent `get_ref(branch)` or `If-Match` `put_ref(branch, ...)` runs
     `ref_recovery_barrier` and `read_or_repair_tok` (step 2) under `LOCK_EX`
     and — provided `.meta/token_seq` and `.meta/tokens/` are intact and
     writable — allocates a **new** sequence number via `allocate_next_token()`
     and writes `.meta/tokens/<branch>`, guaranteeing that no token seen before
     the crash (nor the unpersisted sequence from the crashed call) can ever
     match again. (A subsequent `If-None-Match: *` `put_ref` observes that
     `refs/<branch>` already exists and returns `{lost, precondition_failed}`
     without needing token repair.)

5. **`put_ref(branch, body, if_match_t)` (conditional advance / replacement):**
   - Validate `validate_branch_name(branch)`; if invalid, if `body.empty()`, or
     if `cond.expected_token.empty()`, return
     `{cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, "", ...}` before
     touching disk.
   - Compute `digest = sha256(body)`; if OpenSSL fails, return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Stage `body` into `tmp_body` under `<lineage_root>/.tmp/` via
     `stage_temp_file` (`write` + `fsync` + `close`), recording
     `tmp_ino = uint64_t(st.st_ino)` via `fstat` prior to `close`. Any staging
     failure unlinks `tmp_body` and returns
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`). If
     locking fails, `unlink(tmp_body)` and return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Run `ref_recovery_barrier(branch)`:
     - On failure (`errc_t::corrupt` when `.meta`, `.meta/tokens`, or
       `.meta/token_seq` is absent/invalid; `errc_t::io_error` when a barrier
       open or sync fails), `unlink(tmp_body)`, release locks, and return
       `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
     - If `refs/<branch>` is absent (`ENOENT`), `unlink(tmp_body)`, release
       locks, and return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref does not exist"}`.
       An `If-Match` against an absent key fails its precondition, matching S3
       conditional `PutObject` with `If-Match` on a non-existent key
       (`sections/publication.tex:168-175`).
     - If `refs/<branch>` exists, resolve its current opaque token `current_tok`
       via `read_or_repair_tok` (step 2). If `read_or_repair_tok` fails (for
       example, stored ref exceeds `80` B or `.meta/tokens/<branch>` is
       malformed -> `corrupt`, concurrent truncation -> `short_object`, or
       OS/OpenSSL failure -> `io_error`), `unlink(tmp_body)`, release locks, and
       return `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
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
          `unlink(tmp_body)` (ignoring `ENOENT`), release locks, and classify
          `saved_errno` per section 3.2:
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

#### Failure classification around the conditional commit point

*(M1 design choice mapping POSIX operations onto `cas_outcome_t` per
`poc/CHARTER.md:72,138-141` and `sections/publication.tex:184-205`.)*

In step 4, `link(tmp_body, "refs/<branch>")` is the commit point; in step 5,
`rename(tmp_body, "refs/<branch>")` is the commit point. No automatic retry is
ever performed inside `put_ref` (`sections/publication.tex:156,203`).

| Failure point | `refs/<branch>` mutated by call? | `outcome` | `err` | `version_token` |
| --- | --- | --- | --- | --- |
| Invalid `branch`, empty `body`, or empty `expected_token` | No | `failed_pre_cas` | `invalid_argument` | `""` |
| Pre-commit `sha256(body)`, `stage_temp_file(body)`, or `flock(LOCK_EX)` failure | No | `failed_pre_cas` | `io_error` | `""` |
| `ref_recovery_barrier` failure: missing/invalid `.meta`, `.meta/tokens`, or `.meta/token_seq` (`corrupt`); ref/dir open or `fsync`/`fsync_dir` failure (`io_error`) | No | `failed_pre_cas` | `corrupt` or `io_error` | `""` |
| `If-None-Match: *` finds existing ref (barrier opened `refs/<branch>` or `link` `EEXIST`) | No | `lost` | `precondition_failed` | `""` |
| `If-Match` finds missing ref (`ENOENT`) | No | `lost` | `precondition_failed` | `""` |
| `read_or_repair_tok` fails (`corrupt` on oversized ref or malformed `.meta/tokens/<branch>`, `short_object`, or `io_error`) | No | `failed_pre_cas` | `corrupt`, `short_object`, or `io_error` | `""` |
| `If-Match` observes `current_tok != expected_token` | No | `lost` | `precondition_failed` | `""` |
| `allocate_next_token` fails (`corrupt` or `io_error`) | No | `failed_pre_cas` | `corrupt` or `io_error` | `""` |
| `rename(tmp_body, "refs/<branch>")` fails with `EACCES`, `EPERM`, `ENOENT`, `ENOTDIR`, `EINVAL`, `EROFS`, `EXDEV`, `ENAMETOOLONG`, `ENOSPC`, `EDQUOT`, or `EBUSY` | No | `failed_pre_cas` | `io_error` | `""` |
| `link(tmp_body, "refs/<branch>")` fails with `errno != EEXIST`, or `rename(tmp_body, "refs/<branch>")` fails with any other `errno` (e.g., `EIO`) | Indeterminate (may or may not have mutated) | `unknown` | `uncertain` | `""` |
| Post-`link` / post-`rename`: `fsync_dir("refs")` fails | Yes in namespace (may or may not survive crash) | `unknown` | `uncertain` | `""` |
| Post-`link` / post-`rename`: `.meta/tokens/<branch>` stage/`rename` or `fsync_dir(".meta/tokens")` fails | Yes (token binding missing or stale; repaired by a later `get_ref` or `If-Match` `put_ref` if `.meta/tokens/<branch>` is not malformed and metadata writes succeed) | `unknown` | `uncertain` | `""` |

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
  `.meta/token_seq` is durably initialized once at lineage creation (`last_seq = 0`),
  never re-initialized (an absent `.meta` or `.meta/token_seq` in an existing
  lineage is `errc_t::corrupt`), and strictly monotonic across updates, crashes,
  and process restarts; moreover, every `put_ref` creates its staged file in
  `.tmp/` while the old `refs/<branch>` still holds its inode. Consequently,
  even writing byte-for-byte identical payload bytes back to `refs/<branch>`
  installs a new inode (`tmp_ino != old_ino`) and allocates a strictly greater
  `seq`, producing a fresh token that never collides with any earlier token.

### 3.5 External base objects

*(M1 design choice implementing `poc/CHARTER.md:67-68,134-137,192`,
`sections/design.tex:143-146,198-203`, and `sections/publication.tex:164-165,270`.)*

Pinned external objects (standalone base `.h5` files in M1; `.h5.onion` sidecars
in M4) live outside `<lineage_root>/` under the required `<external_root>/`
configured at `local_store_t::open` (which fails with `errc_t::invalid_argument`
if `external_root` is empty or overlaps `lineage_root` in either direction;
section 3.1).

1. **Key validation and symlink-free `openat` path resolution:**
   - Every external access first calls `validate_external_key(ext.key)`
     (section 2.3: 1..4096 UTF-8 bytes, no NUL, no `\`, no leading or trailing
     `/`, no `"//"`, and no `"."` or `".."` path segment). Validation failure
     returns `errc_t::invalid_argument` without filesystem I/O.
   - To prevent lexical traversal or symlink escape outside `<external_root>`
     (and to prevent blocking when a path names a FIFO), `local_store_t`
     resolves `<external_root>/<ext.key>` component-by-component using a shared
     helper `open_external_regular(ext.key)`:
     1. Open `<external_root>` with
        `O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` (`ENOENT` ->
        `errc_t::not_found`; `ELOOP`, `ENOTDIR`, or any other `errno` ->
        `errc_t::io_error`).
     2. For each intermediate directory segment of `ext.key` (every `/`-delimited
        segment before the final leaf segment), call
        `openat(cur_dfd, segment, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)`
        and close the previous `cur_dfd` (saving `errno` first on error):
        `ENOENT` returns `errc_t::not_found`; any other `errno` — including
        `ELOOP` and `ENOTDIR` (which Linux returns when `O_DIRECTORY | O_NOFOLLOW`
        encounters an intermediate symlink, as well as a non-directory file) —
        returns `errc_t::io_error`.
     3. For the final leaf segment of `ext.key`, call
        `openat(cur_dfd, leaf, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)`
        and close `cur_dfd` (saving `errno` first on error): `ENOENT` returns
        `errc_t::not_found`; `ELOOP` (leaf symlink) or any other `errno` returns
        `errc_t::io_error`.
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

Across all three immutable object classes (and 80-byte branch ref bodies in
section 4.4), read-time validation strictly orders checks so oversized objects
are rejected before allocation and truncation is never misclassified as content
corruption (sections 1.3 and 2.1):

1. **Existence (`errc_t::not_found`):** Missing `<kind>/<id>` (or `refs/<branch>`)
   in the store.
2. **Class size ceiling before allocation (`errc_t::corrupt`):** Whole-object
   readers pass the class maximum byte size to `get_immutable(kind, id, max_size)`
   (`301,989,952` B for packs, `12,320` B for nodes, `9,659` B for commits;
   `80` B for ref bodies in `get_ref`) and reject any larger stored object with
   `errc_t::corrupt` before allocating or reading its payload. Because no valid
   header can declare an expected length above its class maximum, an object
   exceeding the ceiling can never be a truncated prefix (`short_object`).
3. **Fixed-header truncation (`errc_t::short_object`):** Stored object length is
   smaller than the class's fixed header size (`64` B for packs, `32` B for
   nodes, `176` B for commits; `80` B for fixed-size refs), or a requested byte
   range `[offset, offset + len)` exceeds the stored object length.
4. **Header checksum and bounds (`errc_t::corrupt`):** Verify `magic`,
   `header_crc32c` (CRC-32C Castagnoli checksum over all fixed-header bytes
   preceding the checksum field; section 2.2), `version == 1`, zeroed reserved
   fields, and header-level structural bounds that determine the expected object
   length.
5. **Checksum-verified total-length check (`errc_t::short_object` vs `errc_t::corrupt`):**
   Compare actual stored byte length against the expected byte length derived from
   the checksum-verified header:
   - `actual_size < expected_size` $\rightarrow$ `errc_t::short_object`
     (truncated payload, CRC table, or variable-length section).
   - `actual_size > expected_size` $\rightarrow$ `errc_t::corrupt`
     (excess trailing bytes; section 2.1).
6. **Payload integrity and semantic invariants (`errc_t::io_error` / `errc_t::corrupt`):**
   Compute whole-object SHA-256 on whole-object reads (propagating OpenSSL failure
   from `sha256` as `errc_t::io_error`) and compare against `<id>`
   (`errc_t::corrupt` on mismatch), then verify per-page or trailing CRC-32C
   checksums and cross-field / slot / string invariants (`errc_t::corrupt`).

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
2. **Header (read or cached):** If `hdr_cache != nullptr` and `pack_id_hex` is
   present in `hdr_cache->by_pack_id`, use the cached decoded `pack_header_t hdr`
   (saving only the 64-byte header range read). Otherwise read bytes `[0, 64)` via
   `store.get_immutable_range(immutable_kind_t::pack, pack_id_hex, 0, hdr64)`
   (`errc_t::not_found` if missing; `errc_t::short_object` if `< 64` bytes;
   `errc_t::io_error` on I/O error).
3. **Header decode:** On a header-cache miss, decode and verify
   `hdr = decode_pack_header(hdr64)`: check `magic == "H5OSPAK1"`,
   `header_crc32c == crc32c(hdr64[0..59])`, `version == 1`, `reserved0 == 0`,
   `reserved1 == 0^44`, `5 <= page_log2 <= 16`, and
   `1 <= page_count <= (1U << (28 - page_log2))` (`errc_t::corrupt` on any
   failure). If `hdr_cache != nullptr`, store `hdr` in
   `hdr_cache->by_pack_id[pack_id_hex]`.
4. **Stored size against expected size (every call, including cache hits):** Query
   `meta = store.stat_immutable(immutable_kind_t::pack, pack_id_hex)`
   (`errc_t::not_found` / `errc_t::io_error`) and compare `meta.size` against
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
   `errc_t::short_object` / `errc_t::io_error`).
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
   `k_max_node_bytes = 12,320`.
   - Missing object $\rightarrow$ `errc_t::not_found`.
   - Stored size `> 12,320` bytes $\rightarrow$ `errc_t::corrupt` before
     allocation.
   - `< 32` bytes $\rightarrow$ `errc_t::short_object`.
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
  `= 9,659` bytes, passed to `get_immutable(commit, id, k_max_commit_bytes)` to
  reject oversized objects with `errc_t::corrupt` before allocation.

$$\text{commit\_bytes} = 180 + \text{var\_section\_bytes} = 188 + \text{branch\_len} + \text{base\_key\_len} + \text{base\_version\_len} + \text{provenance\_len}\quad(\in [189, 9659]\text{ B}).$$

#### Complete commit decode rules and error mapping

| Check (evaluated in order) | Violation condition | Error raised |
| --- | --- | --- |
| 1. Store lookup & class ceiling | `commits/<id>` absent; or (on `read_commit`) stored size `> 9,659` B in `get_immutable(commit, id, 9659)` before allocation; or I/O error | `errc_t::not_found` / `errc_t::corrupt` / `errc_t::io_error` |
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
little-endian binary payload encoding $H = (C, g, i)$ (class maximum `80` bytes;
any stored ref file larger than `80` bytes is rejected by the backend with
`errc_t::corrupt` before allocating or reading its body). Per the RFC, the ref
carries *"the tip commit C, a generation g that is fresh at every advance, and
an incarnation i that is fresh when the branch is created"*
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

`store_io.hpp` binds the pure byte-level codecs of `format.hpp` (section 4) to `object_store_t` (section 2.3) without issuing any direct POSIX calls
(`poc/CHARTER.md:134-137`). Upper layers (M1 tests and the M2+ storage engine)
read and write lineage packs, radix nodes, commits, branch refs, and pinned
external bases through these typed helpers so receipt checking, SHA-256 content
addressing, per-page CRC-32C checksum verification (for accidental-damage
detection), class byte-size ceilings before allocation, and base-size /
base-digest verification are enforced in one place (`poc/CHARTER.md:67-68,72,192`;
`sections/design.tex:195-203`; `sections/publication.tex:130-140`).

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
     error (`conflict`, `io_error`, etc.).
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
     (`9,659` = `176 + 9,479 + 4`) for `read_commit` (`errc_t::not_found` if
     missing; `errc_t::corrupt` before allocation if the stored size exceeds
     `max_size`; `errc_t::io_error` on OS/transport failure).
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
     2. **Header (read or cached):** If `hdr_cache != nullptr` and `pack_id_hex`
        is present in `hdr_cache->by_pack_id`, use the cached decoded
        `pack_header_t hdr`. Otherwise read bytes `[0, 64)` via
        `store.get_immutable_range(immutable_kind_t::pack, pack_id_hex, 0, hdr64)`
        (`errc_t::not_found` if missing; `errc_t::short_object` if `< 64` bytes;
        `errc_t::io_error` on I/O error).
     3. **Header decode:** On a `hdr_cache` miss, decode and verify
        `hdr = decode_pack_header(hdr64)` (`errc_t::corrupt` on bad magic,
        `header_crc32c` checksum, version, reserved bytes, `page_log2`, or
        `page_count`), and if `hdr_cache != nullptr`, store `hdr` in
        `hdr_cache->by_pack_id[pack_id_hex]`.
     4. **Stored size against expected size (every call, including cache hits):**
        Query `meta = store.stat_immutable(immutable_kind_t::pack, pack_id_hex)`
        (`errc_t::not_found` / `errc_t::io_error`) and compare `meta.size`
        against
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
        `errc_t::short_object` / `errc_t::io_error`).
     8. **CRC check:** Verify `crc32c(tmp_page)` equals the little-endian
        `uint32_t` in `crc_buf` (`errc_t::corrupt` on mismatch).
     9. **Copy to `out`:** Copy `tmp_page` into `out` only after step 8 succeeds.

4. **Typed branch ref operations (`read_ref`, `create_ref`, `advance_ref`):**
   - `read_ref`: validates `branch` (`invalid_argument`), calls
     `store.get_ref(branch)` (`not_found` if absent; `corrupt` before allocation
     if the stored ref body exceeds `k_max_ref_bytes = 80` B or if token metadata
     is corrupt; `io_error` on I/O failure), requires `!raw.version_token.empty()`
     (`corrupt`), decodes `decode_ref(raw.body)` (`< 80` B $\rightarrow$
     `short_object`; `> 80` B or bad magic/version/reserved/CRC-32C checksum/zero
     `generation` or `incarnation` $\rightarrow$ `corrupt`), and returns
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
| `write_pack` | 1. `encode_pack(page_log2, contiguous_pages)` (`5 <= page_log2 <= 16`, non-empty, multiple of $S$, `<= 256 MiB`)<br>2. `digest = sha256(bytes)` (`id = *digest`, `id_hex = format_hex64(id)`)<br>3. `store.put_immutable(pack, id_hex, bytes)`<br>4. Receipt check: `key == "packs/" + id_hex`, `size == bytes.size()`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::io_error`<br>3. `errc_t::conflict` / `errc_t::io_error`<br>4. `errc_t::corrupt` |
| `read_pack` | 1. `parse_hex64(pack_id_hex)`<br>2. `store.get_immutable(pack, pack_id_hex, k_max_pack_bytes)` (`301,989,952` B ceiling before allocation)<br>3. Fixed-header availability: `bytes.size() >= 64`<br>4. `decode_pack_header(bytes[0..63])` (magic, `header_crc32c` checksum, version, `page_log2`, reserved, `page_count`)<br>5. Checksum-verified total size `expected = 64 + N * (S + 4)`:<br>   - `bytes.size() < expected`<br>   - `bytes.size() > expected`<br>6. Whole-object digest `digest = sha256(bytes)` and `*digest == expected_id`:<br>   - `sha256(bytes)` fails<br>   - `*digest != expected_id`<br>7. All $N$ trailing `uint32_t` CRC-32C checksums match `crc32c(page_k)` | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6a. `errc_t::io_error`<br>6b. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `read_pack_page` | 1. Argument checks: `validate_object_id(pack_id_hex)`, `page_size` power of two in `[32, 65536]`, `out.size() == page_size`<br>2. Header (read or cached): on `hdr_cache` hit use cached `pack_header_t`; on miss `get_immutable_range(pack, id, 0, hdr64)`:<br>   - missing key or I/O error<br>   - `< 64` bytes<br>3. Header decode *(on `hdr_cache` miss)*: `decode_pack_header(hdr64)` and cache decoded `hdr`<br>4. Stored size against expected size *(every call, including `hdr_cache` hits)*: `stat_immutable(pack, id)` vs `expected = 64 + N * (S + 4)`:<br>   - missing key or I/O error<br>   - `meta.size < expected`<br>   - `meta.size > expected`<br>5. Page size match: `(1ULL << hdr.page_log2) == page_size`<br>6. Offset alignment and index: `byte_offset >= 64`, `(byte_offset - 64) % page_size == 0`, `k = (byte_offset - 64) / page_size < hdr.page_count`<br>7. Payload and CRC range reads: `get_immutable_range` for payload `[byte_offset, +S)` and CRC `[64 + N*S + 4*k, +4)`<br>8. CRC check: `crc32c(tmp_page) == expected_page_crc` *(whole-pack SHA-256 not checked)*<br>9. Copy `tmp_page` to `out` | 1. `errc_t::invalid_argument`<br>2a. `errc_t::not_found` / `errc_t::io_error`<br>2b. `errc_t::short_object`<br>3. `errc_t::corrupt`<br>4a. `errc_t::not_found` / `errc_t::io_error`<br>4b. `errc_t::short_object`<br>4c. `errc_t::corrupt`<br>5. `errc_t::corrupt`<br>6. `errc_t::corrupt`<br>7. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error`<br>8. `errc_t::corrupt`<br>9. *(succeeds)* |
| `write_node` | 1. `encode_node(node)` (`level <= 7`, `fanout == 256`, slot rules, `>= 1` non-empty slot)<br>2. `digest = sha256(bytes)` (`id = *digest`, `id_hex = format_hex64(id)`)<br>3. `store.put_immutable(node, id_hex, bytes)`<br>4. Receipt check: `key == "nodes/" + id_hex`, `size == 12320`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::io_error`<br>3. `errc_t::conflict` / `errc_t::io_error`<br>4. `errc_t::corrupt` |
| `read_node` | 1. `parse_hex64(node_id_hex)`<br>2. `store.get_immutable(node, node_id_hex, k_max_node_bytes)` (`12,320` B ceiling before allocation)<br>3. Fixed-header availability: `bytes.size() >= 32`<br>4. Fixed-header magic, `header_crc32c` checksum, `version == 1`, `level <= 7`, `slot_encoding == 1`, `fanout == 256`, `reserved == 0^14`<br>5. Checksum-verified total size (`12320` B):<br>   - `bytes.size() < 12320`<br>   - `bytes.size() > 12320`<br>6. Whole-object digest `digest = sha256(bytes)` and `*digest == expected_id`:<br>   - `sha256(bytes)` fails<br>   - `*digest != expected_id`<br>7. Per-slot rules (level-kind separation, `extent` rejected, `non_empty >= 1`, zero padding, non-zero `object_id` for `child`/`page`, aligned `byte_offset`) | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6a. `errc_t::io_error`<br>6b. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `write_commit` | 1. `encode_commit(commit)` (geometry, flags, base/root invariants, string validators)<br>2. `digest = sha256(bytes)` (`id = *digest`, `id_hex = format_hex64(id)`)<br>3. `store.put_immutable(commit, id_hex, bytes)`<br>4. Receipt check: `key == "commits/" + id_hex`, `size == bytes.size()`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::io_error`<br>3. `errc_t::conflict` / `errc_t::io_error`<br>4. `errc_t::corrupt` |
| `read_commit` | 1. `parse_hex64(commit_id_hex)`<br>2. `store.get_immutable(commit, commit_id_hex, k_max_commit_bytes)` (`9,659` B ceiling before allocation)<br>3. Fixed-header availability: `bytes.size() >= 176`<br>4. Fixed-header magic, `header_crc32c` checksum, `version == 1`, `page_log2`, `height`, `flags`, `reserved`, `external_pack_count == 0`, `var_section_bytes in [9, 9479]`<br>5. Checksum-verified total size `expected = 180 + var_section_bytes`:<br>   - `bytes.size() < expected`<br>   - `bytes.size() > expected`<br>6. Whole-object digest `digest = sha256(bytes)` and `*digest == expected_id`:<br>   - `sha256(bytes)` fails<br>   - `*digest != expected_id`<br>7. Trailing `commit_crc32c` checksum, parent/op, empty-map/root, base/`base_limit`, and cursor-bounded variable-string framing/UTF-8/validator invariants | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6a. `errc_t::io_error`<br>6b. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `read_ref` | 1. `validate_branch_name(branch)`<br>2. `store.get_ref(branch)` (`80` B ceiling before allocation)<br>3. `!raw.version_token.empty()`<br>4. Truncated ref body: `raw.body.size() < 80`<br>5. Excess bytes (`> 80`), magic `"H5OSREF1"`, `version == 1`, reserved zero, `crc32c` checksum, non-zero `g` and `i` | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::io_error`<br>3. `errc_t::corrupt`<br>4. `errc_t::short_object`<br>5. `errc_t::corrupt` |
| `create_ref` | 1. `validate_branch_name(branch)`<br>2. `mint_id128()` for `g` and `i`, `encode_ref({tip_commit_id, g, i})`<br>3. `store.put_ref(branch, bytes, if_none_match_star_t{})` | 1. `{failed_pre_cas, errc_t::invalid_argument}`<br>2. `{failed_pre_cas, errc_t::io_error}`<br>3. `{ok, ok}` / `{lost, precondition_failed}` / `{failed_pre_cas, ...}` / `{unknown, uncertain}` |
| `advance_ref` | 1. `validate_branch_name(branch)`, `!is_all_zero(prior.head.incarnation)`, `!prior.version_token.empty()`<br>2. `mint_id128()` (`g != prior.head.generation`), `encode_ref({new_tip_commit_id, g, prior.head.incarnation})`<br>3. `store.put_ref(branch, bytes, if_match_t{prior.version_token})` | 1. `{failed_pre_cas, errc_t::invalid_argument}`<br>2. `{failed_pre_cas, errc_t::io_error}`<br>3. `{ok, ok}` / `{lost, precondition_failed}` / `{failed_pre_cas, ...}` / `{unknown, uncertain}` |
| `read_base_range` | 1. `validate_external_key(binding.key)`, `!binding.sha256 \|\| !is_all_zero(*binding.sha256)`, `offset + out.size()` no overflow<br>2. `store.stat_external({binding.key, binding.version})` *(runs on every call)*:<br>   - non-empty `version` on unversioned store<br>   - missing base object<br>   - I/O or non-regular file<br>3. Bound-size equality *(runs on every call)*:<br>   - `meta.size < binding.size`<br>   - `meta.size > binding.size`<br>4. Requested slice bounds: `offset <= binding.size && out.size() <= binding.size - offset`<br>5. *(If `verify == on && binding.sha256.has_value()` and not cached in `verify_state` under `supports_external_versions && !binding.version.empty()`)* Single-stream `[0, binding.size)` via `get_external_range` into OpenSSL `EVP_sha256()` while capturing `[offset, offset + out.size())`; on match record `verify_state` *(only for immutable snapshots)* and copy captured bytes to `out`<br>6. *(Otherwise: `verify == off`, no recorded digest, or immutable-snapshot `verify_state` cache hit)* `store.get_external_range({binding.key, binding.version}, offset, tmp)` $\rightarrow$ copy `tmp` to `out` | 1. `errc_t::invalid_argument`<br>2a. `errc_t::unsupported`<br>2b. `errc_t::not_found`<br>2c. `errc_t::io_error`<br>3a. `errc_t::short_object`<br>3b. `errc_t::corrupt`<br>4. `errc_t::short_object`<br>5. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error` / `errc_t::corrupt`<br>6. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error` |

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
      test_store_ref_race.cpp                 # NEW: CTest store_ref_race (8-process fork CAS race with delay hook)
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

`OBJSTORE_ENABLE_TEST_HOOKS` (default `ON`) compiles the test-only
critical-section delay hook (`OBJSTORE_TEST_CAS_DELAY_MS`) into
`src/store/local_store.cpp` so `store_ref_race` widens the CAS race window
deterministically (section 7.2); setting `-DOBJSTORE_ENABLE_TEST_HOOKS=OFF`
omits the environment read altogether.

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
  "Enable test-only critical-section delay hooks in local_store_t" ON)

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
  store_ref_race
)

foreach(st IN LISTS OBJSTORE_STORE_TESTS)
  add_executable(test_${st} tests/store/test_${st}.cpp)
  target_link_libraries(test_${st} PRIVATE objstore_store)
  target_include_directories(test_${st} PRIVATE tests/store)
  target_compile_options(test_${st} PRIVATE -Wall -Wextra)
  add_test(NAME ${st} COMMAND test_${st})
endforeach()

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

1. **HDF5-free M1 store configuration (`-DOBJSTORE_WITH_HDF5=OFF`, 13 M1 tests):**

```sh
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
      -B build/hdf5/debug/object-store-vfd-m1 \
      -DCMAKE_BUILD_TYPE=Debug \
      -DOBJSTORE_WITH_HDF5=OFF \
  && cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel \
  && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 --no-tests=error --output-on-failure
```

2. **Full M0 + M1 configuration with HDF5 (`-DCMAKE_PREFIX_PATH=<hdf5-install>`, 24 tests = 11 M0 + 13 M1):**

```sh
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
      -B build/hdf5/debug/object-store-vfd-m1-hdf5 \
      -DCMAKE_BUILD_TYPE=Debug \
      -DOBJSTORE_WITH_HDF5=ON \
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
`-DCMAKE_PREFIX_PATH=<hdf5-install>` exercises `AUTO` detection and must
register and pass all 24 CTest tests.)*

---

## 7. Test plan

### 7.1 Scratch directory, exception-unwinding assertions, and fixture discipline

- **Exception-throwing `CHECK` so RAII cleanup always runs:**
  `tests/store/store_test_common.hpp` defines `objstore_test::failure_t`
  (deriving from `std::runtime_error`) and an HDF5-free `CHECK(cond)` macro that
  prints `file:line: CHECK failed: <expr>` to `stderr` and **throws
  `objstore_test::failure_t`** instead of calling `std::exit(1)`. Every test
  `main` (and every forked child runner in `store_ref_race`) executes its test
  body inside a `try / catch` block (`run_test_main(fn)`) that catches
  `failure_t` and `std::exception` and returns exit code `1` only after stack
  unwinding completes. All local `local_store_t` handles, file descriptors, and
  `scratch_dir_t` instances therefore unwind deterministically even when an
  assertion fails.
- **Disjoint scratch paths (`scratch_dir_t`):**
  `scratch_dir_t` creates a fresh root directory via `mkdtemp(3)` under
  `${TMPDIR:-/tmp}/objstore_m1_<test>_XXXXXX` (falling back to `./objstore_m1_<test>_XXXXXX`
  inside `<workspace>/build/hdf5/debug/...` if `$TMPDIR` is unavailable),
  exposes pre-created sibling paths `dir.lineage_root()` (`<root>/lineage`, or
  not yet created when testing `create_if_missing`) and `dir.external_root()`
  (`<root>/external`) so `lineage_root` and `external_root` are always disjoint
  canonical paths (section 3.5), and recursively removes its own `mkdtemp`-minted
  root in `~scratch_dir_t()`. No test ever writes inside `worktrees/` or `repos/`.
- **Process-local store opens across `fork()` (section 3.1):**
  No test ever holds an open `local_store_t` across `fork()`. Any parent setup
  store used to seed objects before `fork()` is destroyed before `fork()` is
  called, and every child process opens its own `local_store_t` after `fork()`
  (or after `execv()`). All test pipes and temporary descriptors use
  `O_CLOEXEC` (`pipe2(..., O_CLOEXEC)`).
- **CRC recomputation in codec rejection fixtures:**
  In `store_codec_pack`, `store_codec_node`, `store_codec_commit`, and
  `store_codec_ref`, dedicated checksum tests flip 1 bit without updating CRCs,
  whereas **every** field-bound, version, reserved-byte, flag, slot, and string
  rejection fixture recomputes `header_crc32c` (and trailing `commit_crc32c` or
  ref `crc32c` where present) after mutating the target bytes so decoding passes
  all CRC checks and reaches the intended validation branch.
- **Cold caches and isolated fixtures per fault case:**
  In `store_integrity` and `store_base`, each negative fault case runs against a
  fresh fixture directory (or freshly written untouched object key) with a newly
  constructed, cold `pack_header_cache_t` or `base_verify_state_t` so neither an
  earlier mutation nor an earlier cache entry contaminates subsequent cases.
  Warm-cache checks (`pack_header_cache_t` hits in `store_integrity`;
  previously populated `base_verify_state_t` in `store_base`) run in dedicated,
  explicitly named subtests.

### 7.2 CTest matrix

| Test name (CTest) | Executable | Property asserted | Why it fails if the property is false |
| --- | --- | --- | --- |
| `store_hash` | `test_store_hash` | SHA-256 matches NIST FIPS 180-4 vectors (`""` -> `e3b0c442...7852b855`, `"abc"` -> `ba7816bf...15ad`, multi-block 1,000,000 `'a'`); Castagnoli CRC-32C of ASCII `"123456789"` equals `0xE3069283` and `""` equals `0x00000000`; `format_hex64`/`parse_hex64` and `format_hex32`/`parse_hex32` round-trip lowercase hex and reject uppercase `'A'..'F'`, wrong lengths, and non-hex chars with `errc_t::invalid_argument`; `mint_id128()` draws non-zero, distinct 128-bit values; `validate_object_id`, `validate_branch_name` (accepting 1-, 251-, 252-, and **255-byte** branch names; rejecting 0-byte, **256-byte**, leading `.`, `/`, `\\`, and NUL), and `validate_external_key` (rejecting empty, `> 4096` B, leading/trailing `/`, `"//"`, `"."`, `".."`, `\\`, and NUL) enforce exact syntax bounds. | Using IEEE CRC-32 (`0xCBF43926`) instead of Castagnoli CRC-32C fails `0xE3069283`; permissive hex parsing accepts uppercase `'A'..'F'`; capping branch names at 251 bytes (for an obsolete `.tok` suffix) rejects valid 252..255-byte branch names. |
| `store_codec_pack` | `test_store_codec_pack` | `encode_pack` + `decode_pack_header` round-trip for `page_log2 = 5` (`32` B) and `12` (`4096` B); the section 4.1 worked example (`page_log2 = 12`, `page_count = 3`) encodes to **12,364 bytes** (`64` B header + `12,288` B pages at offsets `64`, `4160`, `8256` + `12` B CRC table at `12352..12364`); `< 64` B raises `short_object`; bad magic `"H5OSPAK1"` and raw 1-bit flip (`header_crc32c`) raise `corrupt`; with `header_crc32c` **recomputed** over bytes `0..59`, `version != 1`, non-zero `reserved0`, non-zero byte in `reserved1`, `page_log2` outside `[5,16]`, and `page_count` equal to `0` or `> 2^(28-page_log2)` each independently raise `corrupt`; empty, non-$S$-aligned, or `> 256 MiB` payload input to `encode_pack` raises `invalid_argument`. | Recomputing `header_crc32c` after each header mutation prevents `header_crc32c` from masking a missing `version`, `reserved0`/`reserved1`, `page_log2`, or `page_count` check; checking `header_crc32c` before `< 64` B misclassifies truncation as `corrupt`. |
| `store_codec_node` | `test_store_codec_node` | `encode_node` / `decode_node` round-trip for leaf (`level = 0`, `page` slots) and interior (`level = 1..7`, `child` slots) nodes; the section 4.2 worked example encodes to **12,320 bytes** (`32 + 256 * 48`); `< 32` B and `32..12319` B (with valid 32-B header and valid `header_crc32c`) raise `short_object`; `>= 12321` B (extra byte), bad magic `"H5OSNOD1"`, and raw header 1-bit flip (`header_crc32c`) raise `corrupt`; with `header_crc32c` **recomputed** over bytes `0..27`, `version != 1`, `level > 7`, `slot_encoding != 1`, `fanout != 256`, non-zero header `reserved`, non-zero slot `reserved`, `slot_kind_t::extent` (`kind = 3`), `kind >= 4`, `child` at `level = 0`, `page` at `level >= 1`, `empty` slot with non-zero `object_id`/`byte_offset`, `child`/`page` with all-zero `object_id`, `child` with non-zero `byte_offset`, `page` with `byte_offset < 64` or misaligned `(byte_offset - 64) % 32 != 0` or past max pack payload, and an **all-empty node** (`256` empty slots) each raise `corrupt`. | Recomputing `header_crc32c` forces `decode_node` past the header checksum into each header and slot invariant; omitting M1 gating accepts `extent` (`kind = 3`); failing to require `non_empty_slots >= 1` accepts an all-empty node; `size != 12320 -> corrupt` misclassifies `12319`-byte truncation. |
| `store_codec_commit` | `test_store_codec_commit` | `encode_commit` / `decode_commit` round-trip across root/child, base-free/base-bound, with/without `base_digest`, **255-byte `branch`**, and UTF-8 `provenance`; the section 4.3 worked example encodes to **203 bytes** (`176 + 23 + 4`); `< 176` B and `176..(179 + var_section_bytes)` (truncated variable tail with intact `header_crc32c`) raise `short_object`; extra trailing byte, bad magic `"H5OSCOM1"`, raw header 1-bit flip (`header_crc32c`), and raw variable-string 1-bit flip (`commit_crc32c`) raise `corrupt`; with **both `header_crc32c` and trailing `commit_crc32c` recomputed**, `version != 1`, `page_log2` outside `[5,16]`, `height > 8`, reserved `flags` bits, non-zero `reserved`, `external_pack_count != 0`, `var_section_bytes` outside `[9, 9479]`, all-zero `op_id`, `has_parent` vs `parent_id` mismatch, `(height == 0) != is_all_zero(root_node_id)`, `base_limit > eof`, `base_size < base_limit`, `!has_base` with non-zero `base_limit`/`base_size`/`base_key_len`/`base_version_len`, `has_base_digest` without `has_base` or with zero `base_digest`, invalid `branch`/`base_key`, and truncated/under-consumed string cursors inside `var_section_bytes` each raise `corrupt`. | Recomputing both `header_crc32c` and `commit_crc32c` guarantees every semantic, flag, and variable-string framing check is actually executed rather than short-circuited by a stale CRC; without authenticated `var_section_bytes`, mid-string truncation misclassifies as `corrupt` instead of `short_object`. |
| `store_codec_ref` | `test_store_codec_ref` | `encode_ref` / `decode_ref` round-trip; the section 4.4 worked example (`C = 9f86d081...0a08`, `g = 0123456789abcdef0123456789abcdef`, `i = fedcba9876543210fedcba9876543210`) encodes to **80 bytes** with little-endian CRC-32C **`0xe4a3f4ee`** (`ee f4 a3 e4` at bytes `76..79`); `0..79` B raises `short_object`; `>= 81` B (extra byte), bad magic `"H5OSREF1"`, and raw 1-bit flip (`crc32c`) raise `corrupt`; with trailing `crc32c` **recomputed** over bytes `0..75`, `format_version != 1`, non-zero `reserved_flags`/`reserved_pad`, all-zero `generation`, and all-zero `incarnation` each raise `corrupt`; `encode_ref` rejects zero `g` or zero `i` with `invalid_argument`. | Because `decode_ref` checks `crc32c` before `is_all_zero(generation)` and `is_all_zero(incarnation)`, mutating `g` or `i` to zero without recomputing `crc32c` would fail the CRC check and never test the zero-ID rejection path. |
| `store_local_immutable` | `test_store_local_immutable` | `local_store_t::open` rejects empty `external_root` and overlapping `lineage_root`/`external_root` (either inside or equal to the other) with `errc_t::invalid_argument`; `put_immutable`, `get_immutable` (with `max_size`), `get_immutable_range`, and `stat_immutable` work across `pack`, `node`, and `commit`; first put sets `receipt.created == true` and matching `key`/`size`/`sha256`; re-putting identical bytes succeeds idempotently with `receipt.created == false`; re-putting different bytes returns `errc_t::conflict` and leaves stored bytes untouched; `get_immutable` rejects stored files larger than `max_size` (including sparse files via `truncate(2)`) with `errc_t::corrupt` before reading/allocating; range read past object end returns `errc_t::short_object`; missing immutable or external key returns `errc_t::not_found`; external leaf or intermediate directory symlink (`ELOOP`) and FIFO (`mkfifo`, opened non-blocking via `O_NONBLOCK`) fail with `errc_t::io_error` without blocking; `.tmp/` retains zero staging files. | Allowing default/overlapping `external_root` exposes mutable lineage files through external reads; opening a FIFO without `O_NONBLOCK` hangs indefinitely; skipping `max_size` in `get_immutable` attempts a multi-gigabyte allocation on a sparse corrupt file; using `rename` instead of `link` in `put_immutable` overwrites conflicting keys. |
| `store_local_refs` | `test_store_local_refs` | Raw `local_store_t::get_ref` and `put_ref` using hand-encoded 80-byte bodies (no `store_io` dependency): `open` on a new lineage creates `.meta/token_seq` with `last_seq = 0`; `get_ref` on missing branch returns `not_found`; `put_ref` with `if_none_match_star_t` creates `refs/<branch>` and `.meta/tokens/<branch>` (`cas_outcome_t::ok`, token `E_0 = "v0000000000000001"`), and duplicate create returns `{lost, precondition_failed}`; `put_ref` with `if_match_t{E_0}` returns `{ok, ok, E_1}` (`E_1 != E_0`), and stale `if_match_t{E_0}` returns `{lost, precondition_failed}`; writing **identical 80 bytes** back with `if_match_t{E_1}` mints `E_2 != E_1` and retires `E_1` (`lost`); `if_match_t` on missing branch returns `lost`; **255-byte branch name round-trip** (`put_ref` create, `put_ref` advance, `get_ref` on a 255-char branch verifying `.meta/tokens/<255-char-branch>` fits `NAME_MAX = 255`) succeeds, and 256-char branch fails with `invalid_argument`; `get_ref` on an `81`-byte or sparse `1 MiB` `refs/<branch>` file fails with `errc_t::corrupt` before allocation; deleting `.meta/tokens/<branch>` repairs to a fresh token `E_3 > E_2`; deleting `.meta/token_seq` (or `.meta/`) on an existing lineage fails with `errc_t::corrupt` on `open` (both `create_if_missing = false` and `true`), `get_ref`, and `put_ref` (`failed_pre_cas` + `corrupt`) without re-initializing `token_seq`. | Keeping a `.tok` suffix fails the 255-byte branch round-trip with `ENAMETOOLONG` on `NAME_MAX = 255` filesystems; re-initializing an absent `.meta/token_seq` on an existing lineage re-issues `"v0000000000000001"` and breaks permanent token non-reusability. |
| `store_ref_cas` | `test_store_ref_cas` | Typed `store_io` ref lifecycle (`create_ref`, `advance_ref`, `read_ref`): `create_ref` mints non-zero `(g_0, i_0)` and returns `cas_outcome_t::ok` with `E_0`; duplicate `create_ref` returns `lost` (`precondition_failed`) without modifying the ref; `advance_ref` with `prior` (`E_0`) returns `ok` with `E_1 != E_0`, preserves `head.incarnation == i_0`, and mints `head.generation != g_0`; `advance_ref` with stale `prior` (`E_0`) returns `lost`; **255-byte branch name round-trip** succeeds end to end through `write_commit`, `create_ref`, `read_ref`, `advance_ref`, and `read_commit`; raw `put_ref` writing identical 80-byte ref payload back with `if_match_t{E_1}` yields `E_2 != E_1` and retires `E_1` (`lost`); `read_ref` classifies `< 80`-byte ref bodies as `short_object` and `> 80`-byte or bad-CRC/zero-ID bodies as `corrupt`. | Deriving tokens from payload hashes reuses `E_1` on identical 80-byte ABA writes; failing to copy `prior.head.incarnation` in `advance_ref` breaks M5 branch-creation vs advance reconciliation; treating `< 80`-byte refs as `corrupt` violates `short_object` ordering. |
| `store_token_crash` | `test_store_token_crash` | Typed `store_io` crash recovery and `.meta` corruption handling (section 3.4): (1) after `create_ref` (`E_0`) and `advance_ref` (`E_1`), unlinking `.meta/tokens/<branch>` (simulating a crash between `link`/`rename` of `refs/<branch>` and token-record persistence) and separately leaving a stale `.meta/tokens/<branch>` after an atomic `refs/<branch>` replacement both cause the next `read_ref` (under the `LOCK_EX` recovery barrier) to allocate a fresh token `E_2` unequal to `E_0` and `E_1`, reject stale `advance_ref` with `E_1` (`lost`), and accept `advance_ref` with `E_2` (`ok`); (2) **absent `token_seq` in an existing lineage**: unlinking `.meta/token_seq` (and separately removing `.meta/` after removing its children) in an existing lineage causes `read_ref` to return `errc_t::corrupt`, `advance_ref` / `create_ref` to return `{cas_outcome_t::failed_pre_cas, errc_t::corrupt}`, and a fresh `local_store_t::open` (with `create_if_missing = false` and `create_if_missing = true`) to return `errc_t::corrupt` without re-creating `.meta/token_seq`. | Treating missing/stale `.meta/tokens/<branch>` as unrecoverable wedges a branch after an interrupted CAS, whereas re-initializing a missing `.meta/token_seq` in an existing lineage resets the monotonic counter to `0` and allows old tokens to match again. |
| `store_base` | `test_store_base` | External base binding and full-stream verification (`poc/CHARTER.md:67-68,192`; `sections/evaluation.tex:102-104`): (1) **missing base read**: `read_base_range` on a non-existent `<external_root>/<binding.key>` (and after deleting an existing base file) returns `errc_t::not_found` under both `base_verify_t::off` and `base_verify_t::on` and leaves `0xA5`-filled `out` untouched; (2) shortened base (`actual < binding.size` -> `short_object`), lengthened base (`actual > binding.size` -> `corrupt`), and slice past `binding.size` (`short_object`) are detected on every call; non-empty `binding.version` returns `unsupported` on `local_store_t`; (3) on a `16,384`-byte base file, flipping 1 byte in place at offset `12,000` (**outside** the requested `[0, 64)` read range, preserving file size) succeeds under `base_verify_t::off` (zero-copy default), fails with `errc_t::corrupt` (leaving `0xA5` `out` untouched) under `base_verify_t::on` with a **fresh** `base_verify_state_t`, and—after first running a passing verified read `[0, 64)` on clean bytes to populate `state` and then flipping byte `12,000` in place—**also fails with `errc_t::corrupt`** when called again with that same `&state` (because `local_store_t` lacks immutable external versions and ignores `verify_state`); (4) with `verify == on` and `!binding.sha256.has_value()`, `read_base_range` checks `size == binding.size`, skips SHA-256, and succeeds. | Hashing only the requested `[0, 64)` slice misses corruption at offset `12,000`; honoring `verify_state->digest_verified` on `local_store_t` (`supports_external_versions == false`) misses an in-place mutation of the unversioned POSIX file after the first verified read; omitting the missing-base case leaves `not_found` untested in `read_base_range`. |
| `store_integrity` | `test_store_integrity` | Storage-object integrity, pre-allocation size ceilings, SHA-256 vs CRC separation, and header-cache size enforcement (`poc/CHARTER.md:67,192`; `sections/evaluation.tex:55-57`), using a fresh fixture and cold cache per fault case: (1) for every class (`pack`, `node`, `commit`, `ref`), missing file -> `not_found`, mid-header and mid-body/CRC truncation -> `short_object`, and +1 trailing byte or 1-bit flip -> `corrupt`; (2) **oversized-object rejection per class before allocation**: sparse files exceeding each class maximum (`pack` at `301,989,953` B and `1 TiB`; `node` at `12,321` B and `1 GiB`; `commit` at `9,660` B and `1 GiB`; `ref` at `81` B and `1 MiB`) fail immediately with `errc_t::corrupt` via `read_pack`, `read_node`, `read_commit`, and `read_ref`; (3) **separating SHA-256 check from CRC check**: storing a valid-CRC encoded `pack`, `node`, and `commit` under a different valid 64-hex key `wrong_id != sha256_hex(bytes)` makes `read_pack`, `read_node`, and `read_commit` fail with `errc_t::corrupt` (while `read_pack_page` on `wrong_id` succeeds), and storing a 1-bit-corrupted (bad-CRC) `pack`, `node`, and `commit` under its **recomputed** whole-file SHA-256 key `sha256_hex(corrupt_bytes)` also makes `read_pack`, `read_node`, and `read_commit` fail with `errc_t::corrupt`; (4) in a 3-page pack, flipping 1 bit in page 1 fails `read_pack_page` on page 1 (`corrupt`) while pages 0 and 2 succeed; (5) **pack truncation and growth on a `pack_header_cache_t` hit**: after populating `pack_header_cache_t` via a valid `read_pack_page` on page 0, truncating 1 byte off the trailing CRC table causes the next `read_pack_page` on page 0 **using the warm `hdr_cache`** to return `errc_t::short_object` (and appending 1 byte returns `errc_t::corrupt`); (6) `0xA5`-prefilled output spans stay all-`0xA5` on every error. | Without the valid-CRC/wrong-key and bad-CRC/matching-key pair, a reader that omitted whole-object SHA-256 (or omitted per-page/trailing CRC-32C) would still pass a naive 1-bit flip test; skipping `stat_immutable` on a `pack_header_cache_t` hit misses pack truncation (`short_object`) on warm reads; allocating before checking class ceilings OOMs on sparse 1 TiB files. |
| `store_reopen` | `test_store_reopen` | Multi-process persistence, post-exit range reads of all three immutable classes, and post-exit conditional ref advance (`poc/CHARTER.md:192`): parent creates `scratch_dir_t` (`lineage_root`, `external_root`, and `<root>/manifest.txt`—opening **no** `local_store_t` in the parent) and runs three sequential child processes via `fork` + `execv`, checking `waitpid` (`WIFEXITED(st) && WEXITSTATUS(st) == 0`) after each: (1) `--write <lineage> <ext> <manifest>` opens its own `local_store_t`, writes a 3-page pack, leaf node, root commit `C_0`, and branch `"main"` (`create_ref` -> `E_0`, `head_0`), writes `pack_id`, `node_id`, `C_0`, `E_0`, `head_0`, and expected byte digests into `<manifest>`, closes the store, and exits; (2) `--advance <lineage> <ext> <manifest>` opens a fresh `local_store_t` (`create_if_missing = false`), parses `<manifest>`, performs **post-exit byte-range reads (`get_immutable_range`) on `packs/<pack_id>`** (header `[0, 64)`, page slices, CRC table `[12352, 12364)`, plus `read_pack_page` on pages `0..2`), **`nodes/<node_id>`** (header `[0, 32)` and 48-byte slot ranges `[32 + 48*i, +48)` for slots `0, 1, 2, 255`), and **`commits/<C_0>`** (fixed header `[0, 176)` and variable tail + CRC `[176, 180 + var_section_bytes)`), alongside whole-object `read_pack`/`read_node`/`read_commit`; calls `read_ref("main")` and checks `version_token == E_0` and `head == head_0`; writes child commit `C_1` (`parent_id = C_0`), performs a **conditional advance** `advance_ref(store, "main", loaded_0, C_1)` with the persisted `E_0` (`cas_outcome_t::ok`, `E_1 != E_0`, `incarnation == head_0.incarnation`), verifies a **stale-token advance** reusing `loaded_0` (`E_0`) returns `cas_outcome_t::lost` (`precondition_failed`) and duplicate `create_ref("main", C_1)` returns `lost`, appends `C_1`, `E_1`, `head_1` to `<manifest>`, and exits; (3) `--verify <lineage> <ext> <manifest>` opens a third fresh `local_store_t` (`create_if_missing = false`), verifies `read_ref("main")` equals `(head_1, E_1)`, range-reads `commits/<C_1>`, verifies stale `if_match_t{E_0}` still returns `lost`, and exits. | Only testing whole-object `read_node`/`read_commit` leaves post-exit range reads of nodes and commits untested; stopping after read-only reopen fails to verify that `.meta/token_seq` and `.meta/tokens/main` support conditional `If-Match` advances and stale-token `lost` rejection in a new process; passing expectations via a manifest file and checking `waitpid` prevents a crashing writer or mismatched IDs from passing silently. |
| `store_ref_race` | `test_store_ref_race` | Cross-process CAS serialization with deterministic race-window widening (`poc/CHARTER.md:72`): parent seeds `C_0` in a scoped `local_store_t` that is **destroyed before `fork()`**, sets `OBJSTORE_TEST_CAS_DELAY_MS=50` in the environment (`OBJSTORE_ENABLE_TEST_HOOKS=1`, making `local_store_t::put_ref` sleep `50 ms` between precondition read/check and `link`/`rename` while holding `LOCK_EX`), and runs two 8-process race rounds (`N = 8`), each with `O_CLOEXEC` pipes (`ready_pipe`, `release_pipe`, and per-child `result_pipe[k]`): (1) **Creation race (`If-None-Match: *`):** immediately after `fork()`, child `k` closes `ready_pipe[0]`, `release_pipe[1]`, `result_pipe[k][0]`, and both ends of `result_pipe[j]` for all `j != k`, opens **its own** `local_store_t::open(...)`, prepares `C_k`, writes 1 byte `'R'` to `ready_pipe[1]`, closes `ready_pipe[1]`, and waits (`poll` with `10 s` timeout) for EOF on `release_pipe[0]`; parent closes its unused child-side pipe ends, waits (`poll`, `10 s` timeout) until all 8 `'R'` bytes arrive, then closes `release_pipe[1]` to release all 8 children simultaneously into `create_ref("race", C_k)`; each child writes its fixed-size outcome record to `result_pipe[k][1]`, closes `release_pipe[0]` and `result_pipe[k][1]`, and exits `0` after unwinding its store. Parent polls `result_pipe[0..7][0]` and reaps all 8 children with a `15 s` deadline (sending `SIGKILL` + `waitpid` and failing on timeout), checks `WIFEXITED && WEXITSTATUS == 0` for all 8, asserts **1 `cas_outcome_t::ok` and 7 `cas_outcome_t::lost`**, and verifies in a fresh store open that `read_ref("race")` equals the sole winner's `(attempted_head, version_token)`. (2) **Advance race (`If-Match`):** parent forks 8 fresh children; each child closes unused/sibling pipe ends, opens **its own** `local_store_t`, calls `read_ref("race")` to load `(H_0, E_0)`, writes `'R'` to `ready_pipe[1]` **after** reading `(H_0, E_0)`, closes `ready_pipe[1]`, blocks on `release_pipe[0]` EOF, and on simultaneous release calls `advance_ref("race", prior, C'_k)`, writes its outcome, closes its remaining pipe ends, and exits `0`. Parent enforces the same readiness/timeout/exit checks and asserts **1 `ok`, 7 `lost`**, and `read_ref("race")` matching the winner's `attempted_head` with `incarnation == H_0.incarnation`. | With `OBJSTORE_TEST_CAS_DELAY_MS=50` sleeping `50 ms` after reading `current_tok == E_0` and before `rename`, an unlocked implementation—or a test/implementation that opened `local_store_t` before `fork()` so children share one open `.lock` file description and do not exclude one another under `flock(2)`—lets all 8 children pass the `E_0` check during the `50 ms` window and return `ok` (`ok_count == 8`), failing deterministically instead of passing by timing luck. |

### 7.3 Charter M1 and revision-evidence traceability

Every required M1 exit-evidence check (`poc/CHARTER.md:192`) maps to named CTest
targets in section 7.2:

- **Post-exit byte-range reads of packs, nodes, and commits:** `store_reopen`
  (`get_immutable_range` across `packs/<id>`, `nodes/<id>`, and `commits/<id>`,
  plus `read_pack_page` across all pages, in a fresh child process after writer
  exit).
- **Fresh process reading the persisted conditional token and performing a
  conditional advance (`ok`), plus stale-token advance returning `lost`:**
  `store_reopen` (`--advance` and `--verify` child processes).
- **Missing external base read (`errc_t::not_found`):** `store_base` (via
  `read_base_range` with `base_verify_t::off` and `base_verify_t::on`) and
  `store_local_immutable` (via `stat_external` and `get_external_range`).
- **Absent `.meta/token_seq` (or `.meta/`) in an existing lineage returning
  `errc_t::corrupt` without re-initialization:** `store_local_refs` (raw
  `local_store_t::open`, `get_ref`, and `put_ref`) and `store_token_crash`
  (typed `read_ref`, `create_ref`, `advance_ref`, and store reopen).
- **255-byte branch name round-trip (`.meta/tokens/<branch>` within
  `NAME_MAX = 255`):** `store_local_refs` (raw `put_ref`/`get_ref` on disk),
  `store_ref_cas` (typed `write_commit`, `create_ref`, `read_ref`,
  `advance_ref`, `read_commit`), `store_codec_commit`, and `store_hash`
  (`validate_branch_name` accepting 1..255 bytes and rejecting 256 bytes).
- **Oversized-object rejection per class (`errc_t::corrupt` before allocation):**
  `store_integrity` (sparse files exceeding `301,989,952` B for pack, `12,320` B
  for node, `9,659` B for commit, and `80` B for ref), plus
  `store_local_immutable` (`get_immutable` `max_size`) and `store_local_refs`
  (`get_ref` `> 80` B).
- **Pack truncation (and trailing-byte growth) detected on a
  `pack_header_cache_t` hit:** `store_integrity` (`read_pack_page` returning
  `errc_t::short_object` on truncation and `errc_t::corrupt` on appended bytes
  when `hdr_cache` already holds the pack's decoded 64-byte header).

---

## 8. Implementation order

Every step must compile, link, and pass its gate before the next step begins.
`objstore/CMakeLists.txt` registers **only** the library translation units
(`OBJSTORE_STORE_SOURCES`) and test executables (`OBJSTORE_STORE_TESTS`) that
exist at that step—never pre-registering unimplemented test targets and never
using `if(EXISTS ...)` or `file(GLOB ...)`. Build directories live outside the
working tree under `build/hdf5/debug/...`; every `ctest` command is chained on
`cmake --build` with `&&` and passes `--no-tests=error` so neither stale
binaries nor an unmatched `-R` filter can produce a false pass.

1. **Step 1 — CMake split and `error.hpp` skeleton:**
   - Add `include/objstore/error.hpp` and `src/store/error.cpp`.
   - Update `objstore/CMakeLists.txt` as specified in section 6.2, initially
     setting:
     - `OBJSTORE_STORE_SOURCES` to `src/store/error.cpp`;
     - `OBJSTORE_STORE_TESTS` to empty (`set(OBJSTORE_STORE_TESTS)`);
     - `OBJSTORE_ENABLE_TEST_HOOKS` (`ON` by default) and `OBJSTORE_WITH_HDF5`
       (`AUTO` | `ON` | `OFF`).
   - **Gate:**
     - Configure and build `build/hdf5/debug/object-store-vfd-m1` with
       `-DCMAKE_BUILD_TYPE=Debug -DOBJSTORE_WITH_HDF5=OFF` (`objstore_store`
       compiles and archives cleanly with zero HDF5 dependency; 0 M1 tests are
       registered in this step).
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
   - **Gate:**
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
   - **Gate:**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_codec_(pack|node|commit|ref)$' --no-tests=error --output-on-failure`.

4. **Step 4 — Complete local POSIX backend (`local_store_t`) and raw backend tests:**
   - Implement `include/objstore/local_store.hpp` and the complete
     `src/store/local_store.cpp` in one step so every virtual method of
     `local_store_t` is defined together:
     - `open` validating non-empty disjoint canonical `lineage_root` and
       `external_root`, opening `.lock` with `O_CLOEXEC`, initializing
       `.meta/token_seq` (`last_seq = 0`) and syncing parent directories only
       for a new lineage, and rejecting an existing lineage lacking `.meta` or
       `.meta/token_seq` with `errc_t::corrupt` (sections 3.1 and 3.4);
     - `.tmp/` `stage_temp_file` (`write` + `fsync` + `close`), `fsync_dir`,
       `put_immutable` (`link` + `EEXIST` byte-equality `fsync` + `fsync_dir` vs
       `conflict`), `stat_immutable`, `get_immutable` (rejecting files `> max_size`
       with `errc_t::corrupt` before allocation), and `get_immutable_range`;
     - `stat_external` and `get_external_range` traversing intermediate path
       components with `openat(..., O_NOFOLLOW | O_DIRECTORY)` and opening leaf
       files with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK` + `fstat`
       regular-file enforcement (section 3.5);
     - `get_ref` and `put_ref` (`if_none_match_star_t` and `if_match_t`) under
       `LOCK_EX` with the ref recovery barrier (`fsync` ref file, sync `refs/`
       and `.meta/tokens/`), `.meta/tokens/<branch>` (no `.tok` suffix), 80-byte
       ref size ceiling, ambiguous `link`/`rename` errno classification
       (`cas_outcome_t::unknown` with `errc_t::uncertain`), and the
       `OBJSTORE_ENABLE_TEST_HOOKS` (`OBJSTORE_TEST_CAS_DELAY_MS`) delay hook.
   - Add `tests/store/test_store_local_immutable.cpp` and
     `tests/store/test_store_local_refs.cpp` (exercising raw `get_ref`/`put_ref`
     with hand-encoded 80-byte bodies, 255-byte branch names, oversized ref
     rejection, `.meta/tokens/<branch>` repair, and missing `.meta/token_seq`
     rejection without depending on `store_io`).
   - In `objstore/CMakeLists.txt`, append `src/store/local_store.cpp` to
     `OBJSTORE_STORE_SOURCES` and append `store_local_immutable` and
     `store_local_refs` to `OBJSTORE_STORE_TESTS`.
   - **Gate:**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_local_(immutable|refs)$' --no-tests=error --output-on-failure`.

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
   - **Gate:**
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
   - **Gate:**
     `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_integrity$' --no-tests=error --output-on-failure`.

7. **Step 7 — Multi-process reopen, 8-way fork CAS races, and full-matrix builds:**
   - Implement `tests/store/test_store_reopen.cpp` (three-phase `fork` + `execv`
     manifest-verified post-exit range reads of packs, nodes, and commits, plus
     persisted-token `advance_ref` and stale-token `lost` checks) and
     `tests/store/test_store_ref_race.cpp` (8-process creation and advance races
     with post-`fork` store opens, `OBJSTORE_TEST_CAS_DELAY_MS=50`, readiness
     acknowledgements, simultaneous pipe release, and bounded timeouts), keeping
     `objstore/docs/store-format.md` (this document) synchronized with the code.
   - In `objstore/CMakeLists.txt`, append `store_reopen` and `store_ref_race` to
     `OBJSTORE_STORE_TESTS`, reaching the final `CMakeLists.txt` of section 6.2.
   - **Gate:**
     - Filtered multi-process gate:
       `cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 -R '^store_(reopen|ref_race)$' --no-tests=error --output-on-failure`.
     - Rebuild and run the complete CTest suite in **both**
       `build/hdf5/debug/object-store-vfd-m1` (`13/13` M1 tests with
       `--no-tests=error`) and `build/hdf5/debug/object-store-vfd-m1-hdf5`
       (`24/24` M0 + M1 tests with `--no-tests=error`), plus verify fresh
       build-directory `AUTO` configuration (`24/24` with
       `-DCMAKE_PREFIX_PATH=<hdf5-install>`).

8. **Step 8 — Valgrind per-process memory-safety and file-descriptor leak gate:**
   - Run all 13 `test_store_*` executables under `/usr/bin/valgrind` in the
     HDF5-off Debug build, writing **one log file per process (`vg.%p.log`)** so
     parent and child reports across `fork` and `execv` (`store_reopen` and
     `store_ref_race`) never overwrite or interleave with one another (direct
     invocation is used instead of `ctest -T memcheck` because CTest's memcheck
     handler injects a single non-`%p` `--log-file` per test):
     ```sh
     VG_DIR=build/hdf5/debug/object-store-vfd-m1/valgrind
     rm -rf "${VG_DIR}" && mkdir -p "${VG_DIR}"
     for bin in \
         test_store_hash \
         test_store_codec_pack \
         test_store_codec_node \
         test_store_codec_commit \
         test_store_codec_ref \
         test_store_local_immutable \
         test_store_local_refs \
         test_store_ref_cas \
         test_store_token_crash \
         test_store_base \
         test_store_integrity \
         test_store_reopen \
         test_store_ref_race; do
       /usr/bin/valgrind \
         --leak-check=full \
         --show-leak-kinds=all \
         --track-fds=yes \
         --trace-children=yes \
         --error-exitcode=99 \
         --log-file="${VG_DIR}/vg.%p.log" \
         "build/hdf5/debug/object-store-vfd-m1/${bin}" || exit 1
     done
     set -- "${VG_DIR}"/vg.*.log
     test -f "$1"
     for log in "$@"; do
       grep -q "ERROR SUMMARY: 0 errors from 0 contexts" "${log}" || {
         echo "Valgrind errors in ${log}" >&2
         cat "${log}" >&2
         exit 1
       }
     done
     ```
     *(With Valgrind 3.26 `--track-fds=yes`, any unclosed non-inherited file
     descriptor increments `ERROR SUMMARY` in that process's `vg.<pid>.log`, so
     both memory errors/leaks and leaked descriptors across parent and child
     processes fail the loop immediately.)*
   - **Final gate:** 0 Valgrind errors and 0 leaked file descriptors across
     every generated `vg.<pid>.log` for all 13 M1 tests (including all child
     PIDs spawned by `store_reopen` and `store_ref_race`), `24/24` CTest tests
     green in the HDF5-enabled build, and `git status` clean of untracked build
     or scratch files.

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
6. **Orphan `.tmp/` files after `SIGKILL` or power loss:**
   Normal failures always `unlink` `.tmp/tmp.<pid>.<seq>`, and readers never
   consult `.tmp/`, so crash leftovers cannot corrupt reads or CAS outcomes.
   However, with garbage collection disabled in M1–M7 (`poc/CHARTER.md:177-178`),
   repeated hard crashes (`SIGKILL`) leave unlinked staging files in `.tmp/`
   until the lineage directory is removed or a future GC / startup sweep reaps
   quiescent `.tmp/` entries.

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
   trailing `commit_crc32c`:** Authenticates expected total size before variable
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
2. **Base-size mismatch classification (`actual < bound` -> `short_object`, `actual > bound` -> `corrupt`):** Mirrors native authenticated total-length classification (section 4) and runs via `stat_external` on *every* `read_base_range` call even when `base_verify_state_t` caches a prior SHA-256 pass.
3. **`base_verify_t::on` when no `base_digest` is recorded in the commit (`!binding.sha256.has_value()`):** Enforces `stat_external` `size == binding.size` and range bounds, skips the full-object SHA-256 scan without error, and leaves `digest_verified = false` so global `verify = on` sessions remain compatible with valid digest-less base bindings (`sections/publication.tex:264-265`).
4. **Single-stream SHA-256 base verification:** With `base_verify_t::on` and a recorded digest, `read_base_range` streams the whole base in `256 KiB` chunks, hashes it, and copies the requested range from the same stream only if the digest matches. The result is reused across calls only on a backend with immutable snapshots (`supports_external_versions` and a non-empty `version`); `local_store_t` verifies on every call.
5. **Typed `create_ref` / `advance_ref` returning `write_ref_result_t` (carrying `attempted_head` alongside `cas_outcome_t`):** Avoids double-wrapping four-state CAS outcomes in `result_t` and exposes the exact minted `(C, g, i)` needed by M5 intent-journal recording and race tests, while re-drawing `g` if `g == prior.head.generation`.
6. **Optional `pack_header_cache_t *` on `read_pack_page`:** Defaults to `nullptr`. A session may cache the decoded `pack_header_t` per immutable `pack_id`, which saves the 64-byte header read; the stored pack size is still checked on every call (section 5.3).
7. **`OBJSTORE_WITH_HDF5` tri-state cache string (`AUTO` default, `ON`, `OFF`):** Preserves zero-flag compatibility with M0 `-DCMAKE_PREFIX_PATH=<hdf5-install>` builds while supporting explicit HDF5-free M1 builds (`-DOBJSTORE_WITH_HDF5=OFF`) and strict CI gating (`-DOBJSTORE_WITH_HDF5=ON`).
