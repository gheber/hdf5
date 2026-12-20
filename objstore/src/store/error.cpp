#include "objstore/error.hpp"

namespace objstore {

std::string_view
to_string(errc_t code) noexcept
{
    switch (code) {
        case errc_t::ok:
            return "ok";
        case errc_t::not_found:
            return "not_found";
        case errc_t::short_object:
            return "short_object";
        case errc_t::corrupt:
            return "corrupt";
        case errc_t::precondition_failed:
            return "precondition_failed";
        case errc_t::conflict:
            return "conflict";
        case errc_t::uncertain:
            return "uncertain";
        case errc_t::unsupported:
            return "unsupported";
        case errc_t::invalid_argument:
            return "invalid_argument";
        case errc_t::io_error:
            return "io_error";
    }
    return "unknown";
}

std::string_view
to_string(cas_outcome_t outcome) noexcept
{
    switch (outcome) {
        case cas_outcome_t::ok:
            return "ok";
        case cas_outcome_t::lost:
            return "lost";
        case cas_outcome_t::unknown:
            return "unknown";
        case cas_outcome_t::failed_pre_cas:
            return "failed_pre_cas";
    }
    return "unknown";
}

} // namespace objstore
