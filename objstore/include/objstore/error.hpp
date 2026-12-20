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
    uncertain,           // Conditional write outcome unknown (ambiguous local commit/post-commit failure, or
                         // timeout/5xx/409/retry 412).
    unsupported,         // Capability absent on this backend (e.g., external version on local disk).
    invalid_argument,    // Malformed key/branch syntax, overflow, or invalid caller parameter.
    io_error             // OS, filesystem, permission, lock, or transport failure.
};

enum class cas_outcome_t : std::uint8_t {
    ok = 0,        // Conditional write landed; new version_token is valid.
    lost,          // Definite precondition failure; ref was not modified by this call.
    unknown,       // Indeterminate; ref may or may not have changed.
    failed_pre_cas // Failed before conditional commit point; ref was not modified.
};

struct error_t {
    errc_t      code = errc_t::io_error;
    std::string message;
};

template <class T> using result_t = std::expected<T, error_t>;

std::string_view to_string(errc_t code) noexcept;
std::string_view to_string(cas_outcome_t outcome) noexcept;

} // namespace objstore
