#include "objstore/object_store.hpp"

namespace objstore {
namespace {

// Validation must still return invalid_argument if the diagnostic cannot be allocated.
result_t<void>
invalid_argument(const char *message) noexcept
{
    try {
        return std::unexpected(error_t{errc_t::invalid_argument, message});
    }
    catch (...) {
        return std::unexpected(error_t{errc_t::invalid_argument, {}});
    }
}

// Validate UTF-8 independently of the process locale. The first continuation
// byte rules exclude overlong encodings, surrogates and values above U+10FFFF.
bool
valid_utf8(std::string_view text) noexcept
{
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i++]);
        if (lead < 0x80)
            continue;
        if (lead < 0xc2 || lead > 0xf4)
            return false;

        const std::size_t count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (text.size() - i < count)
            return false;
        const auto first = static_cast<unsigned char>(text[i]);
        if ((lead == 0xe0 && first < 0xa0) || (lead == 0xed && first > 0x9f) ||
            (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first > 0x8f))
            return false;
        for (std::size_t n = 0; n < count; ++n)
            if ((static_cast<unsigned char>(text[i++]) & 0xc0) != 0x80)
                return false;
    }
    return true;
}

} // namespace

std::string_view
kind_prefix(immutable_kind_t kind) noexcept
{
    switch (kind) {
        case immutable_kind_t::pack:
            return "packs";
        case immutable_kind_t::node:
            return "nodes";
        case immutable_kind_t::commit:
            return "commits";
    }
    return {};
}

result_t<void>
validate_object_id(std::string_view id) noexcept
{
    if (!is_lower_hex64(id))
        return invalid_argument("invalid object ID");
    return {};
}

result_t<void>
validate_branch_name(std::string_view branch) noexcept
{
    if (branch.empty() || branch.size() > 255 || branch.front() == '.')
        return invalid_argument("invalid branch name");
    for (char c : branch) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
            c == '_' || c == '-')
            continue;
        return invalid_argument("invalid branch character");
    }
    return {};
}

result_t<void>
validate_external_key(std::string_view key) noexcept
{
    if (key.empty() || key.size() > 4096 || key.contains('\0') || key.contains('\\') || !valid_utf8(key))
        return invalid_argument("invalid external key");

    // Leading, trailing and doubled slashes all yield an empty segment.
    for (;;) {
        const auto slash   = key.find('/');
        const auto segment = key.substr(0, slash);
        if (segment.empty() || segment == "." || segment == "..")
            return invalid_argument("invalid external key segment");
        if (slash == std::string_view::npos)
            return {};
        key.remove_prefix(slash + 1);
    }
}

} // namespace objstore
