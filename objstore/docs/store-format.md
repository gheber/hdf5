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
   `.tmp/` before `link` or `rename` + directory `fsync` so concurrent readers
   and post-exit reopens never observe partial files.
3. **Binary encodings and page checksums:** Use fixed-endian (little-endian)
   version-1 headers with magic bytes, zero-checked reserved fields, whole-object
   SHA-256 keys, and a trailing 4-byte CRC-32C table per pack so page payloads
   stay contiguous at stride $S$ (`sections/design.tex:414-415,501-503`) while
   avoiding 100% checksum space overhead on 32-byte pages.
4. **Ref token and race resolution:** Store head `(C, g, i)` in an 80-byte
   CRC-protected ref body and compare an opaque, durable monotonic version token
   in `<lineage_root>/.meta/` under `flock(LOCK_EX)` so tokens never repeat
   across updates, process restarts, or identical-body ABA writes.
5. **Read-time integrity ordering:** Check existence (`not_found`) before
   authenticated byte-length bounds (`short_object`) and before content digests
   or field invariants (`corrupt`) so truncated objects are never misclassified
   as hash mismatches.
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
    uncertain,           // Conditional write outcome unknown (timeout/5xx/409/retry 412).
    unsupported,         // Capability absent on this backend (e.g., external version on local disk).
    invalid_argument,    // Malformed key/branch syntax, overflow, or invalid caller parameter.
    io_error             // OS, filesystem, permission, lock, or transport failure.
};

enum class cas_outcome_t : std::uint8_t {
    ok = 0,         // Conditional write landed; new version_token is valid.
    lost,           // Definite precondition failure; ref was not modified by this call.
    unknown,        // Indeterminate; ref may or may not have changed (used by M5/M7).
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

Every error path in `object_store_t` and `store_io.hpp` returns an `error_t`
(`std::unexpected(error_t{...})`). On error, typed read helpers return no data
buffer; ranged reads taking an output `std::span<std::byte>` make no validity
promise for buffer contents when returning an error (`poc/CHARTER.md:67`).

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
sha256_t    sha256(std::span<const std::byte> data) noexcept;
std::string sha256_hex(std::span<const std::byte> data);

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
//   Single path segment (no '/', '\', or NUL).
// - External key: 1..4096 UTF-8 bytes, no NUL, no '\', must not start or end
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

    // Reads the entire immutable object <kind>/<id>, or fails with not_found / io_error.
    virtual result_t<std::vector<std::byte>> get_immutable(immutable_kind_t kind,
                                                           std::string_view id) = 0;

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
    // Fails with not_found if refs/<branch> does not exist.
    virtual result_t<ref_object_t> get_ref(std::string_view branch) = 0;

    // Conditionally creates (if_none_match_star_t) or replaces (if_match_t)
    // refs/<branch>. Never retries automatically (`sections/publication.tex:156,203`).
    virtual put_ref_result_t put_ref(std::string_view           branch,
                                     std::span<const std::byte> body,
                                     const ref_condition_t     &cond) = 0;
};

} // namespace objstore
```

---

## 3. Local directory backend

### 3.1 On-disk directory layout

*(M1 design choice implementing `poc/CHARTER.md:132-141` and
`sections/design.tex:128-145`.)*

`local_store_t` takes a `local_store_config_t`:

```cpp
struct local_store_config_t {
    std::filesystem::path lineage_root;              // Required: directory for this lineage
    std::filesystem::path external_root;             // Optional: root for external keys; if empty,
                                                     // defaults to lineage_root.parent_path()
    bool                  create_if_missing = true;  // Create lineage_root layout if absent
};
```

Under `<lineage_root>/`, the backend maintains:

```text
<lineage_root>/
  .lock                     # Empty regular file held open for flock(2)
  .tmp/                     # Same-filesystem staging files for atomic link/rename
    tmp.<pid>.<seq>         # Unlinked before return on all error paths
  .meta/                    # Backend-private conditional-token persistence
    token_seq               # 20-byte monotonic uint64_t token counter record
    refs/
      <branch>.tok          # 60-byte token binding record for refs/<branch>
  packs/
    <id>                    # Immutable native pack (<id> = 64-char lowercase hex SHA-256)
  nodes/
    <id>                    # Immutable radix node (<id> = 64-char lowercase hex SHA-256)
  commits/
    <id>                    # Immutable commit descriptor (<id> = 64-char lowercase hex SHA-256)
  refs/
    <branch>                # Serialized 80-byte ref head H = (C, g, i)
```

External objects referenced by `external_ref_t{key, version}` resolve to
`<external_root>/<key>`, completely outside `<lineage_root>/`
(`sections/design.tex:143-144`). Because POSIX directories do not retain
historical versions per path, `local_store_t::capabilities()` returns
`{ .writable_refs = true, .non_reusable_tokens = true, .supports_external_versions = false }`,
and `stat_external` / `get_external_range` return `errc_t::unsupported` whenever
`!ext.version.empty()`. Every file opened for object or ref reading must satisfy
`S_ISREG(st.st_mode)` via `fstat(fd)`; non-regular files fail with
`errc_t::io_error`.

At `local_store_t::open`:
- If `create_if_missing` is `false` and `<lineage_root>` does not exist, return
  `errc_t::not_found`.
- Ensure `<lineage_root>` and subdirectories `packs`, `nodes`, `commits`,
  `refs`, `.tmp`, `.meta`, and `.meta/refs` exist, `fsync` `<lineage_root>`,
  and open `<lineage_root>/.lock` with `O_CREAT | O_RDWR | O_CLOEXEC` (mode
  `0666` masked by `umask`). `<lineage_root>/.lock` is never unlinked or
  replaced, guaranteeing that all processes lock the same inode.

### 3.2 `fsync` and atomic staging discipline

To ensure correctness across process exit and concurrent readers without ever
exposing partially written files:

1. **Staging helper (`stage_temp_file`):** Generate a unique path
   `<lineage_root>/.tmp/tmp.<pid>.<atomic_counter>`, open with
   `O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC` (mode `0644`; retry with next
   counter on `EEXIST`), write all bytes in a loop handling `EINTR` and short
   `write(2)` calls, call `fsync(fd)`, and check `close(fd) == 0`. On any error,
   `unlink` the temporary path and return `errc_t::io_error`. Because `.tmp/`
   lives inside `<lineage_root>`, `link(2)` and `rename(2)` into sibling
   subdirectories never cross filesystem mounts (`EXDEV`).
2. **Directory sync helper (`fsync_dir`):** Open the target parent directory
   with `O_RDONLY | O_DIRECTORY | O_CLOEXEC`, invoke `fsync(dir_fd)`, and close
   `dir_fd`. Call `fsync_dir` immediately after every successful `link(2)` or
   `rename(2)`.

### 3.3 `put_immutable` behavior when key exists versus absent

For `put_immutable(kind, id, data)`:

1. Validate `validate_object_id(id)` (must be `[0-9a-f]{64}`). Note:
   `put_immutable` at the store layer accepts any valid 64-hex key and computes
   `sha256(data)` into `put_receipt_t::sha256`; the typed `store_io` writers
   derive `id = sha256_hex(data)` and verify the returned receipt
   (`sections/publication.tex:130-135`).
2. Stage `data` into `<lineage_root>/.tmp/tmp.<pid>.<seq>` (`write` + `fsync` +
   `close`).
3. Attempt exclusive atomic creation via `link(tmp_path, target_path)` and
   unconditionally `unlink(tmp_path)`:
   - **Key did not exist (`link` returns 0):** Call `fsync_dir` on
     `<lineage_root>/<kind_dir>`, and return
     `put_receipt_t{ .key = "<kind_dir>/<id>", .version = "", .size = data.size(), .sha256 = sha256(data), .created = true }`.
   - **Key already exists (`link` fails with `EEXIST`):** Open the existing
     `target_path` read-only (`O_RDONLY | O_CLOEXEC`), `fstat` it, read all its
     bytes, and compare length and contents byte-for-byte against `data`
     (`sections/publication.tex:128`):
     - **Identical bytes:** Return idempotent success with `created = false`,
       `size = data.size()`, and `sha256 = sha256(data)`, without modifying the
       on-disk file.
     - **Different bytes (or different length):** Leave the existing file
       untouched and return `errc_t::conflict`.

### 3.4 Stored conditional tokens and lock protocol for refs

*(M1 design choice satisfying `poc/CHARTER.md:72,138-141` and
`sections/publication.tex:23-27,37-39,172-175`.)*

`<lineage_root>/refs/<branch>` stores the raw serialized ref payload bytes `H`
and nothing else, identical to the object body stored on S3 or an emulator. The
conditional version token `E` is **not** computed from the ref bytes and **not**
taken from generation `g`; it is a **stored monotonic token** minted from
`<lineage_root>/.meta/token_seq` and bound in
`<lineage_root>/.meta/refs/<branch>.tok`.

#### Private `.meta` record layouts (little-endian)

- **`<lineage_root>/.meta/token_seq` (20 bytes):**

  | Offset | Width | Type | Field | Constraints |
  | --- | --- | --- | --- | --- |
  | `0` | `8` | `char[8]` | `magic` | ASCII `"H5OSSEQ1"` (`48 35 4f 53 53 45 51 31`) |
  | `8` | `8` | `uint64_t` | `last_seq` | Highest issued sequence number (`>= 1`) |
  | `16` | `4` | `uint32_t` | `crc32c` | CRC-32C of bytes `0..15` |

  Token `seq` (`uint64_t`, `seq >= 1`) formats as the 17-character ASCII string
  `"v"` + 16 lowercase hex digits, e.g., `"v0000000000000001"`. Sequence `0` is
  never issued.

- **`<lineage_root>/.meta/refs/<branch>.tok` (60 bytes):**

  | Offset | Width | Type | Field | Constraints |
  | --- | --- | --- | --- | --- |
  | `0` | `8` | `char[8]` | `magic` | ASCII `"H5OSTOK1"` (`48 35 4f 53 54 4f 4b 31`) |
  | `8` | `8` | `uint64_t` | `token_seq` | Assigned sequence (`>= 1`) |
  | `16` | `8` | `uint64_t` | `ref_inode` | `uint64_t(st.st_ino)` of `refs/<branch>` |
  | `24` | `32` | `uint8_t[32]` | `body_sha256` | SHA-256 of the `refs/<branch>` body bytes |
  | `56` | `4` | `uint32_t` | `crc32c` | CRC-32C of bytes `0..55` |

#### Synchronization protocol

`local_store_t` serializes ref operations across threads in the same instance
with `std::mutex ref_mu_` and across separate instances and processes with
`flock(lock_fd_, LOCK_EX)` (or `LOCK_SH` on unlocked fast reads), retrying
`flock` on `EINTR`:

1. **`allocate_next_token()` (caller holds `ref_mu_` + `LOCK_EX`):**
   - If `.meta/token_seq` is absent, `prev = 0`; else read and validate its 20
     bytes (returning `errc_t::corrupt` if truncated or CRC mismatches).
   - Set `next = prev + 1` (fail with `io_error` on `UINT64_MAX` wrap).
   - Stage the 20-byte `"H5OSSEQ1"` record into `.tmp/`, `fsync`, `rename` over
     `.meta/token_seq`, and `fsync_dir(".meta")`. Return `next`.
2. **Token resolution helper (`read_or_repair_tok`, caller holds `LOCK_EX`):**
   - `fstat` and read `refs/<branch>`.
   - Read `.meta/refs/<branch>.tok`. If valid and `ref_inode == uint64_t(st.st_ino)`
     and `body_sha256 == sha256(body)`, return formatted `token_seq`.
   - If `.tok` is missing or stale (possible only if a previous writer crashed
     after atomically linking/renaming `refs/<branch>` and before updating
     `.tok`), mint `seq = allocate_next_token()`, stage and `rename` `.tok` with
     `(seq, st.st_ino, sha256(body))`, `fsync_dir(".meta/refs")`, and return
     formatted `seq`. Because `tmp` and the old `refs/<branch>` coexisted before
     `rename`, `st.st_ino` always changes on update even if identical ref bytes
     were written back.
3. **`get_ref(branch)`:**
   - Validate `branch`. Acquire `ref_mu_` and `flock(lock_fd_, LOCK_SH)`.
   - Open `<lineage_root>/refs/<branch>`: if `ENOENT`, release locks and return
     `errc_t::not_found`. Read `body` and `fstat`.
   - Read `.meta/refs/<branch>.tok`. If valid and `(ref_inode, body_sha256)`
     matches, release locks and return `ref_object_t{body, token}`.
   - Otherwise drop `LOCK_SH`, acquire `LOCK_EX`, re-read `refs/<branch>` and
     invoke `read_or_repair_tok` to return a consistent `(body, token)` pair.
4. **`put_ref(branch, body, if_none_match_star_t)` (creation):**
   - Validate `branch`; if `body.empty()`, return
     `{failed_pre_cas, invalid_argument, "", ...}`.
   - Stage `body` into `tmp_body` in `.tmp/` (`write` + `fsync` + `close`),
     recording `tmp_ino` via `fstat` before `close`.
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)`.
   - If `lstat("refs/<branch>") == 0`, `unlink(tmp_body)`, release locks, and
     return `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref exists"}`.
   - Allocate `seq = allocate_next_token()`.
   - Execute exclusive directory-entry creation: `link(tmp_body, "refs/<branch>")`
     and `unlink(tmp_body)`. If `link` fails with `EEXIST`, release locks and
     return `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref exists"}`.
     (Any other `link` errno before entry creation returns `failed_pre_cas` with
     `io_error`.)
   - After a successful `link(tmp_body, "refs/<branch>")` and `unlink(tmp_body)`:
     bind `<lineage_root>/.meta/refs/<branch>.tok` to
     `(seq, tmp_ino, sha256(body))` — where `tmp_ino` is the `uint64_t(st.st_ino)`
     of the newly linked ref file recorded via `fstat` before closing `tmp_body`
     — by staging the 60-byte `"H5OSTOK1"` record via `stage_temp_file` in
     `.tmp/`, atomically installing it with
     `rename(tmp_tok, ".meta/refs/<branch>.tok")`, and calling
     `fsync_dir(".meta/refs")`.
   - Call `fsync_dir("refs")` to make the newly linked `refs/<branch>` directory
     entry durable.
   - Release `flock(lock_fd_, LOCK_UN)` and `ref_mu_`, and return
     `put_ref_result_t{ .outcome = cas_outcome_t::ok, .err = errc_t::ok, .version_token = format_token(seq), .message = "" }`
     (where `format_token(seq)` produces `"v"` + 16 lowercase hex digits per
     section 3.4).
   - **Post-`link` error and crash recovery:** Once `link(tmp_body, "refs/<branch>")`
     returns `0`, `refs/<branch>` is visible in the filesystem namespace. Any I/O
     error during `.tok` staging/renaming, `fsync_dir(".meta/refs")`, or
     `fsync_dir("refs")` must therefore release locks and return
     `{cas_outcome_t::unknown, errc_t::uncertain, "", ...}` rather than
     `failed_pre_cas`. Likewise, if the writer crashes after `link` succeeds and
     before `.meta/refs/<branch>.tok` is durably written, `refs/<branch>` exists
     without a matching `.tok` record; the next `get_ref(branch)` or
     `put_ref(branch, ...)` invokes `read_or_repair_tok` (section 3.4,
     step 2) under `LOCK_EX`, which allocates a **new** sequence number via
     `allocate_next_token()` and writes `.tok`, guaranteeing that no token seen
     before the crash (nor the unpersisted sequence from the crashed call) can
     ever match again.

5. **`put_ref(branch, body, if_match_t)` (conditional advance / replacement):**
   - Validate `validate_branch_name(branch)`; if invalid, if `body.empty()`, or
     if `cond.expected_token.empty()`, return
     `{cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, "", ...}` before
     touching disk.
   - Stage `body` into `tmp_body` under `<lineage_root>/.tmp/` via
     `stage_temp_file` (`write` + `fsync` + `close`), recording
     `tmp_ino = uint64_t(st.st_ino)` via `fstat` prior to `close`. Any staging
     failure unlinks `tmp_body` and returns
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Acquire `ref_mu_` and `flock(lock_fd_, LOCK_EX)` (retrying on `EINTR`). If
     locking fails, `unlink(tmp_body)` and return
     `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
   - Probe `<lineage_root>/refs/<branch>`:
     - If absent (`ENOENT`), `unlink(tmp_body)`, release locks, and return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "ref does not exist"}`.
       An `If-Match` against an absent key fails its precondition, matching S3
       conditional `PutObject` with `If-Match` on a non-existent key
       (`sections/publication.tex:168-175`).
     - If `refs/<branch>` exists, resolve its current opaque token `current_tok`
       via `read_or_repair_tok(branch)` (section 3.4, step 2). If
       `read_or_repair_tok` fails (for example, `refs/<branch>` is not a regular
       file -> `io_error`, or `.meta/token_seq` fails validation -> `corrupt`),
       `unlink(tmp_body)`, release locks, and return
       `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
   - Compare `current_tok` and `cond.expected_token` byte-for-byte:
     - **Unequal (`current_tok != cond.expected_token`):** `unlink(tmp_body)`,
       release locks, and return
       `{cas_outcome_t::lost, errc_t::precondition_failed, "", "version token mismatch"}`.
     - **Equal (`current_tok == cond.expected_token`):**
       1. Allocate `seq = allocate_next_token()`. On failure (`corrupt` or
          `io_error`), `refs/<branch>` is still untouched: `unlink(tmp_body)`,
          release locks, and return
          `{cas_outcome_t::failed_pre_cas, err.code, "", err.message}`.
       2. Atomically replace the ref via `rename(tmp_body, "refs/<branch>")`. If
          `rename(2)` fails (`!= 0`), POSIX leaves the existing `refs/<branch>`
          entry intact: `unlink(tmp_body)`, release locks, and return
          `{cas_outcome_t::failed_pre_cas, errc_t::io_error, "", ...}`.
       3. Call `fsync_dir("refs")` to persist the replaced directory entry.
       4. Bind `<lineage_root>/.meta/refs/<branch>.tok` =
          `(seq, tmp_ino, sha256(body))` via `stage_temp_file` in `.tmp/`,
          `rename(tmp_tok, ".meta/refs/<branch>.tok")`, and
          `fsync_dir(".meta/refs")`.
       5. Release `flock(lock_fd_, LOCK_UN)` and `ref_mu_`, and return
          `{cas_outcome_t::ok, errc_t::ok, format_token(seq), ""}`.

#### Failure classification around the conditional commit point

*(M1 design choice mapping POSIX operations onto `cas_outcome_t` per
`poc/CHARTER.md:72,138-141` and `sections/publication.tex:184-205`.)*

In step 4, `link(tmp_body, "refs/<branch>") == 0` is the commit point; in step 5,
`rename(tmp_body, "refs/<branch>") == 0` is the commit point. No automatic retry
is ever performed inside `put_ref` (`sections/publication.tex:156,203`).

| Failure point | `refs/<branch>` mutated by call? | `outcome` | `err` | `version_token` |
| --- | --- | --- | --- | --- |
| Invalid `branch`, empty `body`, or empty `expected_token` | No | `failed_pre_cas` | `invalid_argument` | `""` |
| `stage_temp_file(body)` or `flock(LOCK_EX)` failure | No | `failed_pre_cas` | `io_error` | `""` |
| `If-None-Match: *` finds existing ref (`lstat == 0` or `link` `EEXIST`) | No | `lost` | `precondition_failed` | `""` |
| `If-Match` finds missing ref (`ENOENT`) or `current_tok != expected_token` | No | `lost` | `precondition_failed` | `""` |
| `read_or_repair_tok` or `allocate_next_token` fails (`corrupt` / `io_error`) | No | `failed_pre_cas` | `corrupt` or `io_error` | `""` |
| `link` (non-`EEXIST`) or `rename(tmp_body, "refs/<branch>")` returns `-1` | No | `failed_pre_cas` | `io_error` | `""` |
| Post-`link` / post-`rename`: `fsync_dir("refs")` fails | Yes (may persist across crash) | `unknown` | `uncertain` | `""` |
| Post-`link` / post-`rename`: `.tok` stage, `.tok` `rename`, or `fsync_dir(".meta/refs")` fails | Yes (repaired on next access) | `unknown` | `uncertain` | `""` |

#### Cross-process races and non-reusable tokens

- **Two processes creating one ref (`If-None-Match: *`):** Cooperating
  `local_store_t` processes serialize on `flock(lock_fd_, LOCK_EX)`: the first
  observes `ENOENT`, links `refs/<branch>`, binds `.tok`, and returns `ok`; the
  second acquires `LOCK_EX`, sees `refs/<branch>` via `lstat`, unlinks its
  temporary file, and returns `{lost, precondition_failed}`. Even if two writers
  raced into `link(2)` simultaneously without advisory lock coordination, POSIX
  directory creation is atomic: **exactly one** `link` succeeds and the loser
  fails with `EEXIST`, returning `{lost, precondition_failed}`.
- **Two processes advancing from one token (`If-Match`):** Suppose two processes
  both read `(H_0, E_0)` via `get_ref` and concurrently call
  `put_ref(branch, H_1, if_match_t{E_0})` and
  `put_ref(branch, H_2, if_match_t{E_0})`. `flock(lock_fd_, LOCK_EX)` totally
  orders the critical sections: the first writer observes
  `read_or_repair_tok == E_0`, renames its staged ref over `refs/<branch>`,
  updates `.tok` to `E_1` (`seq_1 > seq_0`), and returns `{ok, ok, E_1}`. The
  second writer then acquires `LOCK_EX`, reads `current_tok == E_1 != E_0`,
  unlinks its staged file without modifying `refs/<branch>`, and returns
  `{lost, precondition_failed}`.
- **Tokens never repeat (permanent ABA immunity):** The RFC enforces
  non-repeating head identity at both the ref-payload layer and the store
  compare-and-swap layer:
  1. At the ref-payload layer, *"Fresh g prevents a return to an earlier head"*
     (`sections/publication.tex:36`).
  2. At the store layer, conditional updates require *"a conditional token, one
     that can never again match after the ref changes, even for a change back to
     earlier content"* (`sections/publication.tex:173-174`).

  `local_store_t` enforces this invariant independently of payload contents:
  `.meta/token_seq` is `fsync`-durable and strictly monotonic across updates,
  crashes, and process restarts, and every `put_ref` creates its staged file in
  `.tmp/` while the old `refs/<branch>` still holds its inode. Consequently,
  even writing byte-for-byte identical payload bytes back to `refs/<branch>`
  installs a new inode (`tmp_ino != old_ino`) and allocates a strictly greater
  `seq`, producing a fresh token that never collides with any earlier token.

### 3.5 External base objects

*(M1 design choice implementing `poc/CHARTER.md:67-68,134-137,192`,
`sections/design.tex:143-146,198-203`, and `sections/publication.tex:164-165,270`.)*

Pinned external objects (standalone base `.h5` files in M1; `.h5.onion` sidecars
in M4) live outside `<lineage_root>/` under `<external_root>/` (which defaults
to `lineage_root.parent_path()` when `local_store_config_t::external_root` is
empty; section 3.1).

1. **Key validation and path resolution:**
   - Every external access first calls `validate_external_key(ext.key)` (section 2.3: 1..4096 UTF-8 bytes, no NUL, no `\`, no leading or trailing
     `/`, no `"//"`, and no `"."` or `".."` path segment). Validation failure
     returns `errc_t::invalid_argument` without filesystem I/O.
   - Valid keys resolve lexically to `<external_root>/<ext.key>`, preventing
     relative traversal above `<external_root>`.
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
   - Open `<external_root>/<ext.key>` with `O_RDONLY | O_CLOEXEC`:
     - `ENOENT` or `ENOTDIR` -> return `errc_t::not_found`.
     - Any other `open(2)` failure -> return `errc_t::io_error`.
   - Call `fstat(fd, &st)` and close `fd`:
     - If `fstat != 0`, `!S_ISREG(st.st_mode)` (directories, FIFOs, sockets,
       device nodes), or `st.st_size < 0`, return `errc_t::io_error`.
   - Return `object_meta_t{ .size = static_cast<std::uint64_t>(st.st_size), .version = "" }`.
4. **`get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out)`:**
   - Validate `validate_external_key(ext.key)` (`invalid_argument`).
   - Check arithmetic bounds: if `out.size() > UINT64_MAX - offset` or
     `offset + out.size() > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())`,
     return `errc_t::invalid_argument`.
   - If `!ext.version.empty()`, return `errc_t::unsupported`.
   - Open `<external_root>/<ext.key>` with `O_RDONLY | O_CLOEXEC` (`ENOENT` /
     `ENOTDIR` -> `errc_t::not_found`; other `errno` -> `errc_t::io_error`).
   - Call `fstat(fd, &st)`: if `fstat != 0`, `!S_ISREG(st.st_mode)`, or
     `st.st_size < 0`, close `fd` and return `errc_t::io_error`. Let
     `file_size = static_cast<std::uint64_t>(st.st_size)`.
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
     - If `pread` returns `< 0` (non-`EINTR`), close `fd` and return
       `errc_t::io_error`.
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

Per charter requirement R7, neither radix nodes nor commits carry an
`H5FD_mem_t` allocation-type field.

Across all three object classes, read-time validation strictly orders checks so
truncation is never misclassified as content corruption (sections 1.3 and 2.1):

1. **Existence (`errc_t::not_found`):** Missing `<kind>/<id>` in the store.
2. **Fixed-header truncation (`errc_t::short_object`):** Stored object length is
   smaller than the class's fixed header size (`64` B for packs, `32` B for
   nodes, `176` B for commits), or a requested byte range `[offset, offset + len)`
   exceeds the stored object length.
3. **Header authentication and bounds (`errc_t::corrupt`):** Verify `magic`,
   `header_crc32c` (CRC-32C Castagnoli over all fixed-header bytes preceding the
   checksum; section 2.2), `version == 1`, zeroed reserved fields, and
   header-level structural bounds that determine the expected object length.
4. **Authenticated total-length check (`errc_t::short_object` vs `errc_t::corrupt`):**
   Compare actual stored byte length against the expected byte length derived from
   the authenticated header:
   - `actual_size < expected_size` $\rightarrow$ `errc_t::short_object`
     (truncated payload, CRC table, or variable-length section).
   - `actual_size > expected_size` $\rightarrow$ `errc_t::corrupt`
     (excess trailing bytes; section 2.1).
5. **Payload integrity and semantic invariants (`errc_t::corrupt`):** Verify
   whole-object SHA-256 against `<id>` (on whole-object reads), per-page or
   trailing CRC-32C values, and cross-field / slot / string invariants.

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
followed by a trailing integrity table of `page_count` little-endian `uint32_t`
CRC-32C checksums (section 1.3). Keeping CRC-32C entries in a trailing array
preserves exact stride-$S$ contiguity starting at offset `64`
(`sections/design.tex:101-102,492-503`) and avoids inline framing overhead on
32-byte pages (`poc/CHARTER.md:159-162`).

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
  $S = 4096\,\text{B}$, and `4,096` pages at $S = 65536\,\text{B}$). Maximum
  valid pack size is $64 + 8{,}388{,}608 \times 36 = 301{,}989{,}952$ bytes
  ($\approx 288\,\text{MiB}$), eliminating 32-bit and 64-bit size overflow.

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
access). Given a page reference `(pack_id, byte_offset)` and expected lineage
page size $S_{\text{lineage}}$, a reader authenticates page $k$ with two metadata
range reads (`[0, 64)` and `[crc_offset, crc_offset + 4)`) alongside the page
payload range read `[byte_offset, byte_offset + S)`:

1. **Header range read `[0, 64)`** (`get_immutable_range(pack, pack_id, 0, hdr)`):
   - Missing object $\rightarrow$ `errc_t::not_found`; `< 64` bytes $\rightarrow$
     `errc_t::short_object`.
   - Verify `magic == "H5OSPAK1"`, `header_crc32c == crc32c(hdr[0..59])`,
     `version == 1`, `reserved0 == 0`, `reserved1 == 0^44`,
     `5 <= page_log2 <= 16`, `(1ULL << page_log2) == S_lineage`, and
     `1 <= page_count <= (1U << (28 - page_log2))`. Any failure $\rightarrow$
     `errc_t::corrupt`.
   - Validate map reference alignment and index: require `byte_offset >= 64`,
     `(byte_offset - 64) % S == 0`, and `k = (byte_offset - 64) / S < page_count`.
     Any failure $\rightarrow$ `errc_t::corrupt` (invalid map slot offset).
   - Verify total object length via `stat_immutable(pack, pack_id)`:
     `meta.size < 64 + N * (S + 4)` $\rightarrow$ `errc_t::short_object`;
     `meta.size > 64 + N * (S + 4)` $\rightarrow$ `errc_t::corrupt`.
     *(Because `packs/<id>` is immutable, the validated `(S, N)` header and size
     check may be cached in memory per `pack_id`; once cached, subsequent page
     reads from that pack skip the header read.)*
2. **CRC-32C entry range read `[crc_offset, crc_offset + 4)`** where
   `crc_offset = 64 + uint64_t(N) * S + 4 * k` (`4` bytes), paired with the
   **page payload range read `[byte_offset, byte_offset + S)`** ($S$ bytes):
   - If either range read exceeds stored object size, `get_immutable_range`
     returns `errc_t::short_object`.
   - Compute `crc32c(payload[0..S-1])` and compare against the little-endian
     `uint32_t` read from `crc_offset`. Mismatch $\rightarrow$ `errc_t::corrupt`
     (caller discards the output buffer and performs no fallback).
   - *(Read-count breakdown:* checking an already-fetched page payload uses the
     **2** metadata range reads `[0, 64)` and `[crc_offset, crc_offset + 4)`;
     fetching and checking an uncached interior page $k > 0$ from cold state
     issues **3** range reads—header, payload, CRC entry—dropping to **2** range
     reads `[byte_offset, byte_offset + S)` + `[crc_offset, crc_offset + 4)` once
     the 64-byte header is cached per `pack_id`, or when `k == 0` coalesces
     `[0, 64 + S)`.)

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

Total node size in M1:
$$\text{node\_bytes} = 32 + 256 \times 48 = 32 + 12{,}288 = \mathbf{12{,}320\text{ bytes}}\quad(\texttt{0x3020}).$$

#### Node structural and decode rules

1. **Length and digests:** Nodes are read whole via
   `get_immutable(immutable_kind_t::node, node_id)`.
   - Missing object $\rightarrow$ `errc_t::not_found`.
   - `< 32` bytes $\rightarrow$ `errc_t::short_object`.
   - Invalid `magic`, `header_crc32c`, `version != 1`, `level > 7`,
     `slot_encoding != 1`, `fanout != 256`, or non-zero `reserved` $\rightarrow$
     `errc_t::corrupt`.
   - `< 12,320` bytes $\rightarrow$ `errc_t::short_object`; `> 12,320` bytes
     $\rightarrow$ `errc_t::corrupt`.
   - `sha256(node_bytes) != parse_hex64(node_id)` $\rightarrow$ `errc_t::corrupt`.
2. **Level-kind separation:**
   - At `level == 0`, every slot must have `kind` $\in \{0\text{ (empty)}, 2\text{ (page)}\}$.
     A `child` slot (`kind == 1`) at `level == 0` raises `errc_t::corrupt`.
   - At `level >= 1` (`1..7`), every slot must have `kind` $\in \{0\text{ (empty)}, 1\text{ (child)}\}$.
     A `page` slot (`kind == 2`) at `level >= 1` raises `errc_t::corrupt`.
   - Any `extent` slot (`kind == 3`, reserved for M6; `poc/CHARTER.md:73,161-169,197`)
     or unknown `kind >= 4` raises `errc_t::corrupt` in M1.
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

1. a **176-byte fixed header** authenticated by `header_crc32c` (including the
   total byte length `var_section_bytes` of the variable tail),
2. **four `uint16_t`-length-prefixed variable fields** (`branch`, `base_key`,
   `base_version`, `provenance`), and
3. a **4-byte trailing `commit_crc32c`** over all preceding bytes.

#### Why include both `header_crc32c` and trailing `commit_crc32c` alongside SHA-256

*(M1 design choice)* `commits/<id>` is always fetched whole and content-addressed
by `<id> = sha256_hex(whole_commit_bytes)` (sections 1.3 and 3.3), so `store_io`
verifies the full SHA-256 against `<id>` on every `read_commit(store, id)`.
Adding the 4-byte `header_crc32c` and 4-byte trailing `commit_crc32c` (8 bytes
total per transaction) provides two essential properties that SHA-256 alone
cannot:

1. **`short_object` versus `corrupt` separation on variable-tail truncation:**
   `header_crc32c` authenticates `var_section_bytes` inside the 176-byte prefix
   *before* `actual_size` is compared to `180 + var_section_bytes`. If a commit
   is truncated mid-string, `actual_size < expected_size` deterministically
   returns `errc_t::short_object` rather than failing a whole-object SHA-256 check
   with `errc_t::corrupt`; conversely, bit-rot in `var_section_bytes` fails
   `header_crc32c` with `errc_t::corrupt` rather than misreporting `short_object`.
2. **Self-authenticating standalone buffer decode:** `decode_commit(bytes)` (used
   by unit tests, diagnostics, and write-side round-trip checks without an
   out-of-band `<id>`) still detects single-bit corruption inside variable strings
   such as `base_key` or `branch` via `commit_crc32c`.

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

Immediately after `provenance` at offset `176 + var_section_bytes`:

| Offset | Width | Type | Field | Bounds and invariants |
| --- | --- | --- | --- | --- |
| `176 + var_section_bytes` | `4` | `uint32_t` | `commit_crc32c` | CRC-32C of bytes `0 .. (176 + var_section_bytes - 1)` |

Total commit size:
$$\text{commit\_bytes} = 180 + \text{var\_section\_bytes} = 188 + \text{branch\_len} + \text{base\_key\_len} + \text{base\_version\_len} + \text{provenance\_len}\quad(\in [189, 9659]\text{ B}).$$

#### Complete commit decode rules and error mapping

| Check (evaluated in order) | Violation condition | Error raised |
| --- | --- | --- |
| 1. Store lookup | `commits/<id>` absent | `errc_t::not_found` |
| 2. Fixed-header availability | `bytes.size() < 176` | `errc_t::short_object` |
| 3. Fixed-header magic & CRC | `magic != "H5OSCOM1"` or `header_crc32c != crc32c(bytes[0..171])` | `errc_t::corrupt` |
| 4. Fixed-header field bounds | `version != 1`, `page_log2` $\notin [5,16]$, `height > 8`, `(flags & ~0x7u) != 0`, `reserved != 0^12`, `external_pack_count != 0`, or `var_section_bytes` $\notin [9, 9479]$ | `errc_t::corrupt` |
| 5. Authenticated total size (short) | `bytes.size() < 180 + var_section_bytes` | `errc_t::short_object` |
| 6. Authenticated total size (excess) | `bytes.size() > 180 + var_section_bytes` | `errc_t::corrupt` |
| 7. Trailing CRC & SHA-256 ID | `commit_crc32c != crc32c(bytes[0..175+var_section_bytes])` or (on `read_commit`) `sha256(bytes) != parse_hex64(id)` | `errc_t::corrupt` |
| 8. Parent & operation invariants | `is_all_zero(op_id)`, `(has_parent && is_all_zero(parent_id))`, or `(!has_parent && !is_all_zero(parent_id))` | `errc_t::corrupt` |
| 9. Empty-map / root invariants | `(height == 0) != is_all_zero(root_node_id)` | `errc_t::corrupt` |
| 10. Base & `base_limit` invariants | `base_limit > eof`; `(!has_base && (base_limit != 0 \|\| base_size != 0))`; `(has_base && base_size < base_limit)`; `(has_base_digest && (!has_base \|\| is_all_zero(base_digest)))`; or `(!has_base_digest && !is_all_zero(base_digest))` | `errc_t::corrupt` |
| 11. Variable framing & string bounds | Any `uint16_t` length prefix overruns `[176, 176 + var_section_bytes)`, sum `8 + branch_len + base_key_len + base_version_len + provenance_len != var_section_bytes`, `branch` fails `validate_branch_name`, `(!has_base && (base_key_len != 0 \|\| base_version_len != 0))`, `(has_base && base_key` fails `validate_external_key)`, `base_version_len > 1024`, `provenance_len > 4096`, or NUL/invalid UTF-8 in `base_version`/`provenance` | `errc_t::corrupt` |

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
under `commits/<sha256_hex(bytes[0..202])>` with zero node or pack objects
allocated.

### 4.4 Ref encoding

*(Experimental M1 encoding per `poc/CHARTER.md:7,171-174` and section 1.3, decision 4,
implementing `sections/publication.tex:20-21,136-140`.)*

A branch ref `<lineage_root>/refs/<branch>` stores an **80-byte**, fixed-size,
little-endian binary payload encoding $H = (C, g, i)$. Per the RFC, the ref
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
     `!= crc32c(bytes[0..75])`, return `errc_t::corrupt`.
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
addressing, per-page CRC-32C authentication, and base-size / base-digest
verification are enforced in one place (`poc/CHARTER.md:67-68,72,192`;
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

// Optional per-session cache of authenticated immutable pack headers and byte
// lengths for read_pack_page (section 4.1). Not synchronized internally;
// share across threads only with external locking.
struct pack_header_cache_t {
    struct entry_t {
        pack_header_t header      = {};
        std::uint64_t object_size = 0; // Verified == 64 + N * (S + 4)
    };
    std::unordered_map<std::string, entry_t> by_pack_id;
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
// reads on the same open handle. One instance belongs to one open session/pin.
struct base_verify_state_t {
    bool          digest_verified = false;
    std::string   key;
    std::string   version;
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
   - Compute `id = sha256(encoded)` and `id_hex = format_hex64(id)`.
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
   - Fetch the entire object via `store.get_immutable(kind, *_id_hex)`
     (`errc_t::not_found` if missing).
   - Apply the fixed-header truncation check (`short_object`), fixed-header
     magic/CRC/bounds authentication (`corrupt`), and authenticated total-length
     comparison (`actual < expected` -> `short_object`; `actual > expected` ->
     `corrupt`) **before** checking `sha256(bytes) == expected_id` (`corrupt`),
     preserving the section 1.3 decision 5 invariant that truncated objects never
     misclassify as hash mismatches.
   - Verify `sha256(bytes) == expected_id` (`errc_t::corrupt` on mismatch) and
     verify all payload CRCs and structural invariants (`per-page CRC-32C` on
     `read_pack`; slot rules on `read_node`; trailing `commit_crc32c` and commit
     field invariants on `read_commit`).

3. **Single-page pack reader (`read_pack_page`):**
   - Whole-object SHA-256 is **not** checked on `read_pack_page`
     (`sections/design.tex:196-198`; section 4.1): reading an entire
     16 MiB pack to authenticate one 4 KiB page would defeat ranged access.
   - Validate `pack_id_hex` (`validate_object_id`), check that `page_size` is a
     power of two in `[32, 65536]`, and require `out.size() == page_size`
     (`errc_t::invalid_argument`).
   - If `hdr_cache == nullptr` or `pack_id_hex` is absent from
     `hdr_cache->by_pack_id`:
     1. Read bytes `[0, 64)` via `store.get_immutable_range(pack, pack_id_hex, 0, hdr64)`
        (`not_found` if missing; `short_object` if `< 64` bytes).
     2. Authenticate and decode `hdr = decode_pack_header(hdr64)` (`corrupt` on
        bad magic, `header_crc32c`, version, reserved bytes, `page_log2`, or
        `page_count`).
     3. Query `meta = store.stat_immutable(pack, pack_id_hex)` and compare
        `meta.size` against `expected_size = 64 + uint64_t(hdr.page_count) * ((1ULL << hdr.page_log2) + 4)`:
        `meta.size < expected_size` -> `errc_t::short_object`;
        `meta.size > expected_size` -> `errc_t::corrupt`.
     4. If `hdr_cache != nullptr`, cache `{hdr, meta.size}` under `pack_id_hex`
        (safe because `packs/<id>` is immutable).
   - Check `(1ULL << hdr.page_log2) == page_size` (`errc_t::corrupt` if the pack
     header disagrees with the lineage page size).
   - Check `byte_offset >= 64`, `(byte_offset - 64) % page_size == 0`, and
     `k = (byte_offset - 64) / page_size < hdr.page_count` (`errc_t::corrupt` on
     misaligned or out-of-range slot offset).
   - Read payload `[byte_offset, byte_offset + page_size)` into internal buffer
     `tmp_page` and read CRC entry `[64 + N * page_size + 4 * k, +4)` into
     `crc_buf` via `store.get_immutable_range` (`not_found` / `short_object` /
     `io_error`).
   - Verify `crc32c(tmp_page)` equals the little-endian `uint32_t` in `crc_buf`
     (`errc_t::corrupt` on mismatch). Only after this check succeeds, copy
     `tmp_page` into `out`.

4. **Typed branch ref operations (`read_ref`, `create_ref`, `advance_ref`):**
   - `read_ref`: validates `branch` (`invalid_argument`), calls
     `store.get_ref(branch)` (`not_found` / `corrupt` / `io_error`), requires
     `!raw.version_token.empty()` (`corrupt`), decodes `decode_ref(raw.body)`
     (`< 80` B -> `short_object`; `> 80` B or bad magic/version/reserved/CRC/zero-id
     -> `corrupt`), and returns `loaded_ref_t{head, raw.version_token}`.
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
   - **Bound-size check on every call:** Whether `verify` is `off` or `on` (and
     even after a digest check has been cached in `verify_state`), every call
     validates `binding.key` (`invalid_argument`), checks arithmetic overflow on
     `offset + out.size()` (`invalid_argument`), calls
     `meta = store.stat_external({binding.key, binding.version})` (`unsupported`
     if `!binding.version.empty()` on local disk; `not_found` if absent;
     `io_error` on OS/non-regular-file error), and compares `meta.size` against
     `binding.size`:
     - `meta.size < binding.size` -> `errc_t::short_object`
     - `meta.size > binding.size` -> `errc_t::corrupt`
     Then checks `offset <= binding.size && out.size() <= binding.size - offset`
     (`errc_t::short_object` if the requested slice exceeds `binding.size`).
   - **When the full-object SHA-256 check runs and how it is cached per open:**
     - The full-object SHA-256 check runs **only** when
       `verify == base_verify_t::on` **and** `binding.sha256.has_value()`.
     - It executes synchronously during `read_base_range` immediately after the
       `stat_external` bound-size and range-bounds checks succeed and **before**
       copying any requested range bytes to `out`.
     - If `verify_state != nullptr` and `verify_state->digest_verified` is
       already `true` with matching `(key, version, size, sha256)` equal to
       `(binding.key, binding.version, binding.size, *binding.sha256)`, the
       full-object SHA-256 scan is skipped for the remainder of that open handle's
       lifetime (while the `stat_external` `meta.size == binding.size` check
       continues to run on every call). If `verify_state == nullptr`, the
       full-object scan runs uncached on that call.
     - During the scan, `read_base_range` streams `[0, binding.size)` through
       `store.get_external_range` in fixed `256 KiB` chunks into an incremental
       OpenSSL `EVP_MD_CTX` (`EVP_sha256()`), keeping memory $O(1)$ regardless
       of base file size. A concurrent truncation during the scan returns
       `errc_t::short_object`; a digest mismatch (`computed != *binding.sha256`)
       leaves `digest_verified = false`, leaves `out` untouched, and returns
       `errc_t::corrupt`. Only a matching digest sets
       `verify_state->digest_verified = true` and records `(key, version, size, sha256)`.
     - **When `verify == base_verify_t::on` and `!binding.sha256.has_value()`
       (no digest recorded in the commit):** `read_base_range` enforces the
       `stat_external` `meta.size == binding.size` check and range bounds as
       usual, skips the SHA-256 scan (leaving `digest_verified = false`), and
       reads the requested range without error (`sections/publication.tex:264-265`:
       *"Recorded checksums let the reader detect corruption where available"*).
   - Finally, `read_base_range` reads `[offset, offset + out.size())` via
     `store.get_external_range` into internal scratch memory (returning
     `short_object` if concurrently truncated after `stat_external`) and copies
     the verified slice into `out`.

### 5.4 Ordered check and error table by operation

Checks for each operation execute strictly top-to-bottom; the first failing
condition aborts the operation and returns no payload bytes.

| Operation | Ordered checks (1 -> N) | Error / outcome raised on failure |
| --- | --- | --- |
| `write_pack` | 1. `encode_pack(page_log2, contiguous_pages)` (`5 <= page_log2 <= 16`, non-empty, multiple of $S$, `<= 256 MiB`)<br>2. `store.put_immutable(pack, id_hex, bytes)`<br>3. Receipt check: `key == "packs/" + id_hex`, `size == bytes.size()`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::conflict` / `errc_t::io_error`<br>3. `errc_t::corrupt` |
| `read_pack` | 1. `parse_hex64(pack_id_hex)`<br>2. `store.get_immutable(pack, pack_id_hex)`<br>3. Fixed-header availability: `bytes.size() >= 64`<br>4. `decode_pack_header(bytes[0..63])` (magic, `header_crc32c`, version, `page_log2`, reserved, `page_count`)<br>5. Authenticated total size `expected = 64 + N * (S + 4)`:<br>   - `bytes.size() < expected`<br>   - `bytes.size() > expected`<br>6. Whole-object digest: `sha256(bytes) == expected_id`<br>7. All $N$ trailing `uint32_t` CRC-32C entries match `crc32c(page_k)` | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `read_pack_page` | 1. `validate_object_id(pack_id_hex)`, `page_size` power-of-two in `[32, 65536]`, `out.size() == page_size`<br>2. *(On `hdr_cache` miss)* `get_immutable_range(pack, id, 0, hdr64)`:<br>   - missing key<br>   - `< 64` bytes<br>3. *(On `hdr_cache` miss)* `decode_pack_header(hdr64)`<br>4. *(On `hdr_cache` miss)* `stat_immutable(pack, id)` vs `expected = 64 + N * (S + 4)`:<br>   - `meta.size < expected`<br>   - `meta.size > expected`<br>5. `(1ULL << hdr.page_log2) == page_size`, `byte_offset >= 64`, `(byte_offset - 64) % page_size == 0`, `k < hdr.page_count`<br>6. `get_immutable_range` for payload `[byte_offset, +S)` and CRC `[64 + N*S + 4*k, +4)`<br>7. `crc32c(tmp_page) == expected_page_crc` *(whole-pack SHA-256 not checked)* | 1. `errc_t::invalid_argument`<br>2a. `errc_t::not_found` / `errc_t::io_error`<br>2b. `errc_t::short_object`<br>3. `errc_t::corrupt`<br>4a. `errc_t::short_object`<br>4b. `errc_t::corrupt`<br>5. `errc_t::corrupt`<br>6. `errc_t::not_found` / `errc_t::short_object` / `errc_t::io_error`<br>7. `errc_t::corrupt` |
| `write_node` | 1. `encode_node(node)` (`level <= 7`, `fanout == 256`, slot rules, `>= 1` non-empty slot)<br>2. `store.put_immutable(node, id_hex, bytes)`<br>3. Receipt check: `key == "nodes/" + id_hex`, `size == 12320`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::conflict` / `errc_t::io_error`<br>3. `errc_t::corrupt` |
| `read_node` | 1. `parse_hex64(node_id_hex)`<br>2. `store.get_immutable(node, node_id_hex)`<br>3. Fixed-header availability: `bytes.size() >= 32`<br>4. Fixed-header magic, `header_crc32c`, `version == 1`, `level <= 7`, `slot_encoding == 1`, `fanout == 256`, `reserved == 0^14`<br>5. Authenticated total size (`12320` B):<br>   - `bytes.size() < 12320`<br>   - `bytes.size() > 12320`<br>6. Whole-object digest: `sha256(bytes) == expected_id`<br>7. Per-slot rules (level-kind separation, `extent` rejected, `non_empty >= 1`, zero padding, aligned `byte_offset`) | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `write_commit` | 1. `encode_commit(commit)` (geometry, flags, base/root invariants, string validators)<br>2. `store.put_immutable(commit, id_hex, bytes)`<br>3. Receipt check: `key == "commits/" + id_hex`, `size == bytes.size()`, `sha256 == id` | 1. `errc_t::invalid_argument`<br>2. `errc_t::conflict` / `errc_t::io_error`<br>3. `errc_t::corrupt` |
| `read_commit` | 1. `parse_hex64(commit_id_hex)`<br>2. `store.get_immutable(commit, commit_id_hex)`<br>3. Fixed-header availability: `bytes.size() >= 176`<br>4. Fixed-header magic, `header_crc32c`, `version == 1`, `page_log2`, `height`, `flags`, `reserved`, `external_pack_count == 0`, `var_section_bytes in [9, 9479]`<br>5. Authenticated total size `expected = 180 + var_section_bytes`:<br>   - `bytes.size() < expected`<br>   - `bytes.size() > expected`<br>6. Whole-object digest `sha256(bytes) == expected_id` and trailing `commit_crc32c`<br>7. Parent/op, empty-map/root, base/`base_limit`, and variable-string framing/UTF-8/validator invariants | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::io_error`<br>3. `errc_t::short_object`<br>4. `errc_t::corrupt`<br>5a. `errc_t::short_object`<br>5b. `errc_t::corrupt`<br>6. `errc_t::corrupt`<br>7. `errc_t::corrupt` |
| `read_ref` | 1. `validate_branch_name(branch)`<br>2. `store.get_ref(branch)`<br>3. `!raw.version_token.empty()`<br>4. Truncated ref body: `raw.body.size() < 80`<br>5. Excess bytes (`> 80`), magic `"H5OSREF1"`, `version == 1`, reserved zero, `crc32c`, non-zero `g` and `i` | 1. `errc_t::invalid_argument`<br>2. `errc_t::not_found` / `errc_t::corrupt` / `errc_t::io_error`<br>3. `errc_t::corrupt`<br>4. `errc_t::short_object`<br>5. `errc_t::corrupt` |
| `create_ref` | 1. `validate_branch_name(branch)`<br>2. `mint_id128()` for `g` and `i`, `encode_ref({tip_commit_id, g, i})`<br>3. `store.put_ref(branch, bytes, if_none_match_star_t{})` | 1. `{failed_pre_cas, errc_t::invalid_argument}`<br>2. `{failed_pre_cas, errc_t::io_error}`<br>3. `{ok, ok}` / `{lost, precondition_failed}` / `{failed_pre_cas, ...}` / `{unknown, uncertain}` |
| `advance_ref` | 1. `validate_branch_name(branch)`, `!is_all_zero(prior.head.incarnation)`, `!prior.version_token.empty()`<br>2. `mint_id128()` (`g != prior.head.generation`), `encode_ref({new_tip_commit_id, g, prior.head.incarnation})`<br>3. `store.put_ref(branch, bytes, if_match_t{prior.version_token})` | 1. `{failed_pre_cas, errc_t::invalid_argument}`<br>2. `{failed_pre_cas, errc_t::io_error}`<br>3. `{ok, ok}` / `{lost, precondition_failed}` / `{failed_pre_cas, ...}` / `{unknown, uncertain}` |
| `read_base_range` | 1. `validate_external_key(binding.key)`, `!binding.sha256 \|\| !is_all_zero(*binding.sha256)`, `offset + out.size()` no overflow<br>2. `store.stat_external({binding.key, binding.version})` *(runs on every call)*:<br>   - non-empty `version` on local store<br>   - missing base object<br>   - I/O or non-regular file<br>3. Bound-size equality *(runs on every call)*:<br>   - `meta.size < binding.size`<br>   - `meta.size > binding.size`<br>4. Requested slice bounds: `offset <= binding.size && out.size() <= binding.size - offset`<br>5. *(Only if `verify == on && binding.sha256.has_value()` and not cached in `verify_state`)* Stream `[0, binding.size)` via `get_external_range` and check `sha256 == *binding.sha256`<br>6. `store.get_external_range({binding.key, binding.version}, offset, tmp)` -> copy `tmp` to `out` | 1. `errc_t::invalid_argument`<br>2a. `errc_t::unsupported`<br>2b. `errc_t::not_found`<br>2c. `errc_t::io_error`<br>3a. `errc_t::short_object`<br>3b. `errc_t::corrupt`<br>4. `errc_t::short_object`<br>5. `errc_t::short_object` / `errc_t::io_error` / `errc_t::corrupt`<br>6. `errc_t::short_object` / `errc_t::io_error` |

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
      format.hpp                              # NEW: pack/node/commit/ref structs & pure codecs (section 4)
      local_store.hpp                         # NEW: local_store_config_t, local_store_t (section 3.1)
      store_io.hpp                            # NEW: typed store readers/writers & integrity checks (§5)
  src/
    probe_core.hpp                            # Existing M0 probe internals (unchanged)
    probe_core.cpp                            # Existing M0 probe internals (unchanged)
    probe_vfd.cpp                             # Existing M0 probe VFD (unchanged)
    store/
      error.cpp                               # NEW: to_string(errc_t), to_string(cas_outcome_t)
      hash.cpp                                # NEW: OpenSSL EVP SHA-256, RAND_bytes, table-driven CRC-32C, hex
      object_store.cpp                        # NEW: kind_prefix, validate_object_id/branch_name/external_key
      format.cpp                              # NEW: encode/decode for pack headers, packs, nodes, commits, refs
      local_store.cpp                         # NEW: POSIX directory backend, staging, fsync, flock, .meta tokens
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
      store_test_common.hpp                   # NEW: HDF5-free CHECK macro & RAII scratch-dir helper
      test_store_hash.cpp                     # NEW: CTest store_hash
      test_store_codec_pack.cpp               # NEW: CTest store_codec_pack
      test_store_codec_node.cpp               # NEW: CTest store_codec_node
      test_store_codec_commit.cpp             # NEW: CTest store_codec_commit
      test_store_codec_ref.cpp                # NEW: CTest store_codec_ref
      test_store_local_immutable.cpp          # NEW: CTest store_local_immutable
      test_store_reopen.cpp                   # NEW: CTest store_reopen (two-process fork+execv)
      test_store_ref_cas.cpp                  # NEW: CTest store_ref_cas
      test_store_ref_race.cpp                 # NEW: CTest store_ref_race (8-process fork race)
      test_store_integrity.cpp                # NEW: CTest store_integrity
      test_store_base.cpp                     # NEW: CTest store_base
      test_store_token_crash.cpp              # NEW: CTest store_token_crash
```

Header completion notes for `include/objstore/`:
- In `include/objstore/format.hpp`, include `k_ref_encoded_size`, `ref_head_t`,
  `encode_ref`, and `decode_ref` (section 4.4) alongside the pack/node/commit
  declarations of sections 4.1 to 4.3, and set
  `inline constexpr std::uint64_t k_default_pack_target = 16ULL << 20;` (`16 MiB`,
  matching `poc/CHARTER.md:159-160`).
- `include/objstore/local_store.hpp` exposes `local_store_config_t` (section 3.1)
  and the concrete backend class without leaking POSIX headers (`<sys/file.h>`,
  etc.) into public consumers:

```cpp
#pragma once

#include <filesystem>
#include <memory>

#include "objstore/error.hpp"
#include "objstore/object_store.hpp"

namespace objstore {

struct local_store_config_t {
    std::filesystem::path lineage_root;
    std::filesystem::path external_root;
    bool                  create_if_missing = true;
};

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
                                                   std::string_view id) override;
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
link dependencies. `OBJSTORE_WITH_HDF5` defaults to `AUTO` so existing M0
invocations supplying `-DCMAKE_PREFIX_PATH=<hdf5-install>` (or `-DHDF5_ROOT=...`)
automatically find HDF5 and build `objstore_probe` plus all 11 M0 tests with
unchanged target and CTest names, while environments without HDF5 (or explicit
`-DOBJSTORE_WITH_HDF5=OFF`) build and test `objstore_store` cleanly:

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

add_library(objstore_store STATIC
  src/store/error.cpp
  src/store/hash.cpp
  src/store/object_store.cpp
  src/store/format.cpp
  src/store/local_store.cpp
  src/store/store_io.cpp
)
target_include_directories(objstore_store PUBLIC include PRIVATE src)
target_link_libraries(objstore_store PRIVATE OpenSSL::Crypto)
target_compile_options(objstore_store PRIVATE -Wall -Wextra)

foreach(st
    store_hash
    store_codec_pack
    store_codec_node
    store_codec_commit
    store_codec_ref
    store_local_immutable
    store_reopen
    store_ref_cas
    store_ref_race
    store_integrity
    store_base
    store_token_crash)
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

1. **HDF5-free M1 store configuration (`-DOBJSTORE_WITH_HDF5=OFF`, 12 M1 tests):**

```sh
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
      -B build/hdf5/debug/object-store-vfd-m1 \
      -DCMAKE_BUILD_TYPE=Debug \
      -DOBJSTORE_WITH_HDF5=OFF \
  && cmake --build build/hdf5/debug/object-store-vfd-m1 --parallel \
  && ctest --test-dir build/hdf5/debug/object-store-vfd-m1 --output-on-failure
```

2. **Full M0 + M1 configuration with HDF5 (`-DCMAKE_PREFIX_PATH=<hdf5-install>`, 23 tests = 11 M0 + 12 M1):**

```sh
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore \
      -B build/hdf5/debug/object-store-vfd-m1-hdf5 \
      -DCMAKE_BUILD_TYPE=Debug \
      -DOBJSTORE_WITH_HDF5=ON \
      -DCMAKE_PREFIX_PATH=<hdf5-install> \
  && cmake --build build/hdf5/debug/object-store-vfd-m1-hdf5 --parallel \
  && ctest --test-dir build/hdf5/debug/object-store-vfd-m1-hdf5 --output-on-failure
```

*(Omitting `-DOBJSTORE_WITH_HDF5=ON` in command 2 exercises the default `AUTO`
path against `<hdf5-install>` and must register and pass the identical 23 CTest
tests.)*

---

## 7. Test plan

### 7.1 Scratch directory and assertion discipline

- `tests/store/store_test_common.hpp` provides an HDF5-free `CHECK(cond)` macro
  (printing `file:line: CHECK failed: <expr>` to `stderr` and calling
  `std::exit(1)`, matching M0's `tests/common.hpp` convention) plus an RAII
  `scratch_dir_t` helper.
- `scratch_dir_t` creates a fresh directory via `mkdtemp(3)` under
  `${TMPDIR:-/tmp}/objstore_m1_<test>_XXXXXX` (or under the CTest current
  working directory inside `<workspace>/build/hdf5/debug/...` when `$TMPDIR` is
  unavailable) and recursively removes its own `mkdtemp`-minted directory in its
  destructor. No test ever writes inside `worktrees/` or `repos/`.

### 7.2 CTest matrix

| Test name (CTest) | Executable | Property asserted | Why it fails if the property is false |
| --- | --- | --- | --- |
| `store_hash` | `test_store_hash` | SHA-256 matches NIST FIPS 180-4 vectors (`""` -> `e3b0c442...7852b855`, `"abc"` -> `ba7816bf...15ad`, multi-block 1,000,000 `'a'`); Castagnoli CRC-32C of ASCII `"123456789"` equals `0xE3069283` and `""` equals `0x00000000`; `format_hex64`/`parse_hex64` and `format_hex32`/`parse_hex32` round-trip lowercase hex and reject uppercase `'A'..'F'`, wrong lengths, and non-hex chars with `errc_t::invalid_argument`; `mint_id128()` draws non-zero, distinct 128-bit values; key/branch/external-key validators reject uppercase IDs, leading `.`, `/`, `\\`, `..`, and NUL. | Using IEEE CRC-32 (`0xCBF43926`) instead of Castagnoli CRC-32C fails `0xE3069283`; permissive `std::from_chars`/`sscanf` hex parsing accepts uppercase `'A'..'F'` and fails the `invalid_argument` check; unseeded or zeroed `mint_id128()` fails non-zero/inequality assertions. |
| `store_codec_pack` | `test_store_codec_pack` | `encode_pack` + `decode_pack_header` round-trip for `page_log2 = 5` (`32` B) and `12` (`4096` B); the section 4.1 worked example (`page_log2 = 12`, `page_count = 3`) encodes to **12,364 bytes** (`64` B header + `12,288` B pages at offsets `64`, `4160`, `8256` + `12` B CRC table at `12352..12364`); `< 64` B raises `short_object`; bad magic `"H5OSPAK1"`, flipped byte (`header_crc32c`), `version != 1`, non-zero `reserved0`/`reserved1`, `page_log2` outside `[5,16]`, or `page_count` outside `[1, 2^(28-page_log2)]` raises `corrupt`; empty or non-$S$-aligned input to `encode_pack` raises `invalid_argument`. | Misaligned padding or omitting the trailing `4 * N` CRC table changes the encoded size away from `12364`; checking `header_crc32c` before `< 64` length check misclassifies truncation as `corrupt` instead of `short_object`; ignoring reserved bytes lets mutated reserved fields return `ok`. |
| `store_codec_node` | `test_store_codec_node` | `encode_node` / `decode_node` round-trip for leaf (`level = 0`, `page` slots) and interior (`level = 1..7`, `child` slots) nodes; the section 4.2 worked example encodes to **12,320 bytes** (`32 + 256 * 48`); `< 32` B and `32..12319` B (with valid 32-B header) raise `short_object`; `>= 12321` B (extra byte), flipped header/slot byte, non-zero header or slot `reserved` bytes, bad magic `"H5OSNOD1"`, `version != 1`, `level > 7`, `slot_encoding != 1`, or `fanout != 256` raises `corrupt`; `slot_kind_t::extent` (`kind = 3`), `child` at `level = 0`, `page` at `level >= 1`, `empty` slot with non-zero payload, misaligned `byte_offset`, and an **all-empty node** (`256` empty slots) are all rejected with `corrupt`. | Allowing 40/41-byte unpadded slots changes size away from `12320`; forgetting M1 gating accepts `extent` (`kind = 3`); failing to require `non_empty_slots >= 1` accepts an all-empty node; checking total length as `!= 12320 -> corrupt` misclassifies `12319`-byte truncation instead of returning `short_object`. |
| `store_codec_commit` | `test_store_codec_commit` | `encode_commit` / `decode_commit` round-trip across root/child, base-free/base-bound, with/without `base_digest`, and UTF-8 `provenance`; the section 4.3 worked example (`branch = "main"`, base `"data/big.h5"` size `40960`, empty version, no base digest, empty map, empty provenance) encodes to **203 bytes** (`176 + 23 + 4`); `< 176` B and `176..(179 + var_section_bytes)` (truncated variable tail with intact `header_crc32c`) raise `short_object`; extra trailing byte, bad magic `"H5OSCOM1"`, bit flip in header or variable string (`header_crc32c` / `commit_crc32c`), reserved flag/pad bits non-zero, `external_pack_count != 0`, zero `op_id`, `(height == 0) != is_all_zero(root_node_id)`, `base_limit > eof`, `base_size < base_limit`, or `has_base_digest` without `has_base` raises `corrupt`. | Without `header_crc32c` authenticating `var_section_bytes` ahead of `commit_crc32c`, truncating 5 bytes off the variable tail fails CRC with `corrupt` instead of `short_object`; without trailing `commit_crc32c`, flipping one character in `branch` inside standalone `decode_commit` goes undetected. |
| `store_codec_ref` | `test_store_codec_ref` | `encode_ref` / `decode_ref` round-trip; the section 4.4 worked example (`C = 9f86d081...0a08`, `g = 0123456789abcdef0123456789abcdef`, `i = fedcba9876543210fedcba9876543210`) encodes to **80 bytes** with little-endian CRC-32C **`0xe4a3f4ee`** (`ee f4 a3 e4` at bytes `76..79`); `0..79` B raises `short_object`; `>= 81` B (extra byte), bad magic `"H5OSREF1"`, `version != 1`, non-zero `reserved_flags`/`reserved_pad`, 1-bit flip (`crc32c`), all-zero `generation`, or all-zero `incarnation` raises `corrupt`; `encode_ref` rejects zero `g` or zero `i` with `invalid_argument`. | Wrong endianness, wrong field offset, or wrong CRC polynomial produces bytes `76..79` unequal to `ee f4 a3 e4` or length `!= 80`; checking `bytes.size() != 80 -> corrupt` fails the `0..79` `short_object` assertion. |
| `store_local_immutable` | `test_store_local_immutable` | `local_store_t` `put_immutable`, `get_immutable`, `get_immutable_range`, and `stat_immutable` work across `pack`, `node`, and `commit`; first put sets `receipt.created == true` and matching `key`/`size`/`sha256`; re-putting identical bytes at the same key succeeds idempotently with `receipt.created == false`; re-putting different bytes (same length and different length) returns `errc_t::conflict` and leaves the stored bytes untouched; range read past object end (`offset + len > size` or `offset > size`) returns `errc_t::short_object`; missing key returns `errc_t::not_found`; `<lineage_root>/.tmp` contains zero leftover staging files. | Using `rename` instead of `link` in `put_immutable` silently overwrites existing keys with different bytes instead of returning `conflict`; skipping `EEXIST` byte comparison rejects idempotent retries; returning partial `pread` counts instead of checking bounds misses `short_object`. |
| `store_reopen` | `test_store_reopen` | Cross-process persistence after writer exit (`poc/CHARTER.md:192`): parent `fork`+`execv`s `test_store_reopen --write <dir>` which writes a 3-page pack, leaf node, commit, and `"main"` ref via `store_io` and exits (`waitpid` status `0`); parent then `fork`+`execv`s a fresh process `test_store_reopen --read <dir>` (`create_if_missing = false`) which resolves `"main"` via `read_ref`, loads commit, node, whole pack, and each page via `read_pack_page`, and verifies exact byte and ID equality. | Keeping ref tokens, headers, or object state only in process memory (or failing to flush/stage files out of `.tmp/` into `packs/`, `nodes/`, `commits/`, `refs/`, and `.meta/`) causes the fresh reader process to fail with `not_found`, `corrupt`, or mismatched tokens/bytes. |
| `store_ref_cas` | `test_store_ref_cas` | `create_ref` succeeds (`cas_outcome_t::ok`, token `E_0`); second `create_ref` on same branch returns `cas_outcome_t::lost` (`errc_t::precondition_failed`) without modifying ref; `advance_ref` with `E_0` succeeds (`ok`, token `E_1 != E_0`, `incarnation` preserved, `generation` fresh); `advance_ref` with stale `E_0` returns `lost`; raw `put_ref` writing **identical 80 bytes** back with `if_match_t{E_1}` succeeds with new token `E_2 != E_1` and subsequent `if_match_t{E_1}` returns `lost` (ABA token non-reusability; `sections/publication.tex:172-175`); `put_ref` with `if_match_t` on a non-existent branch returns `lost` (`precondition_failed`). | Deriving `version_token` from `sha256(body)` or `crc32c(body)` re-issues `E_1` when identical bytes are written back (`E_2 == E_1`), failing the non-reusable token check; implementing `If-Match` as create-or-replace fails the missing-ref `lost` check. |
| `store_ref_race` | `test_store_ref_race` | Cross-process CAS serialization (`poc/CHARTER.md:72`): (1) `N = 8` forked child processes released simultaneously via a pipe barrier race to `create_ref("race", C_k)` on one `lineage_root`; exactly 1 child gets `cas_outcome_t::ok`, 7 get `cas_outcome_t::lost`, and `read_ref("race")` equals the winner's `attempted_head` and `version_token`. (2) All 8 children read `(H_0, E_0)`, barrier-sync, and race to `advance_ref("race", prior, C'_k)`; exactly 1 gets `ok`, 7 get `lost`, and final `read_ref("race")` matches the single winner's `attempted_head` (with `incarnation == H_0.incarnation`). | Missing or broken `flock(LOCK_EX)` around read-compare-rename in `If-Match` (or non-exclusive creation in `If-None-Match: *`) lets `>= 2` processes observe `E_0` and both return `cas_outcome_t::ok`, silently clobbering a "successful" winner. |
| `store_integrity` | `test_store_integrity` | Storage-object integrity and no-fallback rules (`poc/CHARTER.md:67,192`; `sections/evaluation.tex:55-57`): for every object kind (`pack`, `node`, `commit`, `ref`), deleting the file yields `not_found`, truncating (both mid-header and mid-body/CRC) yields `short_object`, and appending 1 byte or flipping 1 bit yields `corrupt` via `read_pack`, `read_pack_page`, `read_node`, `read_commit`, and `read_ref`. In a 3-page pack, flipping 1 bit inside page 1 causes `read_pack_page` on page 1 (and whole `read_pack`) to fail with `corrupt`, while `read_pack_page` on unaffected pages 0 and 2 **succeeds without reporting page 1's corruption** *(deliberate property of sub-pack ranged verification)*. Pre-filled `0xA5` sentinel output spans remain completely untouched (`all 0xA5`) on every error case. | Skipping `stat_immutable` in `read_pack_page` misses trailing CRC truncation on page 0; computing whole-pack SHA-256 inside `read_pack_page` causes page 0 reads to fail when page 1 is corrupted; reading directly into caller `out` before CRC verification leaks corrupted bytes over the `0xA5` sentinel on error. |
| `store_base` | `test_store_base` | External base binding and optional verification (`poc/CHARTER.md:67-68,192`; `sections/evaluation.tex:102-104`): `read_base_range` detects shortened base (`actual < bound` -> `short_object`) and lengthened base (`actual > bound` -> `corrupt`) on **every** call under both `base_verify_t::off` and `base_verify_t::on` (even after `verify_state.digest_verified == true`); non-empty `binding.version` returns `unsupported` on `local_store_t`; in-place 1-byte flip (same file size) passes under `base_verify_t::off` (proving zero-copy default) and fails with `corrupt` (leaving `0xA5` sentinel `out` untouched) under `base_verify_t::on` when `binding.sha256` is recorded; with `verify == on` and `!binding.sha256.has_value()`, `read_base_range` checks `size == binding.size`, skips SHA-256 (`digest_verified` stays `false`), and succeeds. | Caching or skipping `stat_external` after the first read misses post-open base truncation/growth; hashing by default fails the zero-copy unverified test or mutates `verify_state`; treating absent `binding.sha256` as an error breaks `base_verify_t::on` opens on valid digest-less commits. |
| `store_token_crash` | `test_store_token_crash` | Crash recovery between `refs/<branch>` link/rename and `.meta/refs/<branch>.tok` persistence (section 3.4): after creating and advancing a ref (recording tokens `E_0`, `E_1`), delete `.meta/refs/<branch>.tok` (and separately test stale `.tok` left behind after an atomic `refs/<branch>` replacement) to simulate a mid-CAS crash; verify the next `read_ref` repairs `.tok` via `allocate_next_token()` and returns a new token `E_2` unequal to both `E_0` and `E_1`, stale `advance_ref` with `E_1` returns `lost`, and `advance_ref` with `E_2` returns `ok`. | If `get_ref` crashed or treated missing `.tok` as `corrupt`, post-crash recovery would wedge the branch; if repair reset sequence numbering or reused `E_1`, an old holder of `E_1` could suffer an ABA false match. |

---

## 8. Implementation order

Each step ends with an explicit compile-and-test gate in external build
directories (`build/hdf5/debug/...`); always gate `ctest` on the `cmake --build`
exit code (`&&`) so stale test binaries can never produce a false pass.

1. **Step 1 — CMake split and `error.hpp` skeleton:**
   - Add `include/objstore/error.hpp` and `src/store/error.cpp`, and update
     `objstore/CMakeLists.txt` with `OBJSTORE_WITH_HDF5` (`AUTO|ON|OFF`) and
     the `objstore_store` static library target (temporarily listing only
     `src/store/error.cpp` until later steps add each translation unit).
   - **Gate:** Configure and build `build/hdf5/debug/object-store-vfd-m1` with
     `-DOBJSTORE_WITH_HDF5=OFF` (proving zero HDF5 dependency), and configure,
     build, and pass all **11 existing M0 tests** in
     `build/hdf5/debug/object-store-vfd-m1-hdf5` with
     `-DCMAKE_PREFIX_PATH=<hdf5-install>`.

2. **Step 2 — SHA-256, Castagnoli CRC-32C, CSPRNG IDs, and syntax validators:**
   - Implement `include/objstore/hash.hpp`, `src/store/hash.cpp` (OpenSSL EVP
     SHA-256, `RAND_bytes` `mint_id128`, internal 256-entry reflected Castagnoli
     `0x82F63B78` CRC-32C table, strict lowercase hex codecs),
     `include/objstore/object_store.hpp`, `src/store/object_store.cpp`
     (`kind_prefix` and key/branch/external-key validators),
     `tests/store/store_test_common.hpp`, and `tests/store/test_store_hash.cpp`.
   - **Gate:** `cmake --build ... && ctest --test-dir ... -R '^store_hash$' --output-on-failure`.

3. **Step 3 — Experimental binary codecs (pack, node, commit, ref):**
   - Implement `include/objstore/format.hpp` (setting
     `k_default_pack_target = 16ULL << 20`) and `src/store/format.cpp`, plus
     `test_store_codec_pack.cpp`, `test_store_codec_node.cpp`,
     `test_store_codec_commit.cpp`, and `test_store_codec_ref.cpp` asserting the
     exact worked-example byte lengths (`12364`, `12320`, `203`, `80`), ref CRC
     `0xe4a3f4ee`, and every `short_object` vs `corrupt` rejection path.
   - **Gate:** `cmake --build ... && ctest --test-dir ... -R '^store_codec_' --output-on-failure`.

4. **Step 4 — Local backend open, atomic staging, immutable objects, and external bases:**
   - Implement `include/objstore/local_store.hpp` and the directory setup,
     `.tmp/` `stage_temp_file` (`write` + `fsync` + `close`), `fsync_dir`,
     `put_immutable` (`link` + `EEXIST` byte-equality vs `conflict`),
     `stat_immutable`, `get_immutable`, `get_immutable_range`, `stat_external`,
     and `get_external_range` paths in `src/store/local_store.cpp`, plus
     `tests/store/test_store_local_immutable.cpp`.
   - **Gate:** `cmake --build ... && ctest --test-dir ... -R '^store_local_immutable$' --output-on-failure`.

5. **Step 5 — Local backend durable monotonic tokens and conditional refs:**
   - Complete `get_ref` and `put_ref` (`if_none_match_star_t` and `if_match_t`)
     in `src/store/local_store.cpp` with `<lineage_root>/.lock` (`flock`),
     `.meta/token_seq` (`H5OSSEQ1`), `.meta/refs/<branch>.tok` (`H5OSTOK1`), and
     `read_or_repair_tok`, plus `test_store_ref_cas.cpp` and
     `test_store_token_crash.cpp`.
   - **Gate:** `cmake --build ... && ctest --test-dir ... -R '^store_(ref_cas|token_crash)$' --output-on-failure`.

6. **Step 6 — Typed store I/O, receipt checks, and external base verification:**
   - Implement `include/objstore/store_io.hpp` and `src/store/store_io.cpp`
     (`write_pack`/`read_pack`/`read_pack_page`, `write_node`/`read_node`,
     `write_commit`/`read_commit`, `read_ref`/`create_ref`/`advance_ref`, and
     `read_base_range` with `base_verify_t` and `base_verify_state_t`), plus
     `tests/store/test_store_base.cpp`.
   - **Gate:** `cmake --build ... && ctest --test-dir ... -R '^store_base$' --output-on-failure`.

7. **Step 7 — End-to-end corruption, truncation, and page-isolation matrix:**
   - Implement `tests/store/test_store_integrity.cpp` covering delete
     (`not_found`), header/body truncation (`short_object`), extra-byte/bit-flip
     (`corrupt`), multi-page `read_pack_page` error isolation, and untouched
     sentinel buffers across all four object kinds.
   - **Gate:** `cmake --build ... && ctest --test-dir ... -R '^store_integrity$' --output-on-failure`.

8. **Step 8 — Cross-process reopen, 8-way fork CAS races, and format documentation:**
   - Implement `tests/store/test_store_reopen.cpp` (`fork`+`execv` writer/reader)
     and `tests/store/test_store_ref_race.cpp` (8-process creation and advance
     races), and keep `objstore/docs/store-format.md` (this document) in step with the code.
   - **Gate:** Rebuild and run the full CTest suite in **both**
     `build/hdf5/debug/object-store-vfd-m1` (`12/12` M1 tests) and
     `build/hdf5/debug/object-store-vfd-m1-hdf5` (`23/23` M0 + M1 tests).

9. **Step 9 — Valgrind memory-safety and file-descriptor leak gate:**
   - Run all 12 `store_*` test binaries under Valgrind in the HDF5-off Debug
     build with child-process tracking and fd tracking enabled:
     ```sh
     ctest --test-dir build/hdf5/debug/object-store-vfd-m1 \
           --overwrite MemoryCheckCommand=/usr/bin/valgrind \
           --overwrite "MemoryCheckCommandOptions=--leak-check=full --show-leak-kinds=all --track-fds=yes --trace-children=yes --error-exitcode=1" \
           -T memcheck --output-on-failure
     ```
     *(Note: confirm every opened directory fd, `.lock` fd, and pipe fd across
     `fork` uses `O_CLOEXEC` / ` pipe2(..., O_CLOEXEC)` or explicit close before
     exit so `--track-fds=yes` reports zero leaked descriptors.)*
   - **Final gate:** 0 Valgrind errors/leaked fds across all 12 M1 tests, `23/23`
     tests green in the HDF5-enabled build, and `git status` clean of untracked
     build or scratch files.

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
   - Second, `ref_inode` inside `.meta/refs/<branch>.tok` is used only to detect
     whether a previous writer crashed *between* `rename(tmp_body, "refs/<branch>")`
     and updating `.tok`. Because `tmp_body` is allocated in `.tmp/` *while the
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
   default `base_verify_t::off` policy (or when a commit omitted `base_digest`),
   and goes undetected after the first verified read of an open handle when
   `base_verify_state_t` caches `digest_verified = true`. Callers on local disk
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
4. **Streaming `256 KiB`-chunked OpenSSL EVP SHA-256 scan for `base_verify_t::on`, cached per open in `base_verify_state_t`:** Bounds verification memory to $O(1)$ on large base `.h5` files and avoids $O(\text{reads} \times \text{base\_size})$ quadratic hashing within one open session.
5. **Typed `create_ref` / `advance_ref` returning `write_ref_result_t` (carrying `attempted_head` alongside `cas_outcome_t`):** Avoids double-wrapping four-state CAS outcomes in `result_t` and exposes the exact minted `(C, g, i)` needed by M5 intent-journal recording and race tests, while re-drawing `g` if `g == prior.head.generation`.
6. **Optional `pack_header_cache_t *` on `read_pack_page`:** Defaults to `nullptr` (stateless verification) while allowing M2+ sessions to cache the authenticated `(pack_header_t, object_size)` pair per immutable `pack_id`, cutting cold interior-page validation from 3 range/stat metadata operations to 2 range reads (payload + 4-byte CRC).
7. **`OBJSTORE_WITH_HDF5` tri-state cache string (`AUTO` default, `ON`, `OFF`):** Preserves zero-flag compatibility with M0 `-DCMAKE_PREFIX_PATH=<hdf5-install>` builds while supporting explicit HDF5-free M1 builds (`-DOBJSTORE_WITH_HDF5=OFF`) and strict CI gating (`-DOBJSTORE_WITH_HDF5=ON`).
