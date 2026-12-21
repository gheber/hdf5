#include "objstore/engine.hpp"

namespace objstore {

std::string_view
to_string(reason_t reason) noexcept
{
    switch (reason) {
        case reason_t::none:
            return "none";
        case reason_t::overflow:
            return "overflow";
        case reason_t::beyond_eoa:
            return "beyond_eoa";
        case reason_t::bad_state:
            return "bad_state";
        case reason_t::read_only:
            return "read_only";
        case reason_t::bad_config:
            return "bad_config";
        case reason_t::sticky_error:
            return "sticky_error";
        case reason_t::eoa_ne_eof:
            return "eoa_ne_eof";
        case reason_t::upload_failed:
            return "upload_failed";
        case reason_t::conflict:
            return "conflict";
        case reason_t::ref_pre_cas:
            return "ref_pre_cas";
        case reason_t::cas_lost:
            return "cas_lost";
        case reason_t::cas_unknown:
            return "cas_unknown";
        case reason_t::journal_failed:
            return "journal_failed";
        case reason_t::journal_uncertain:
            return "journal_uncertain";
        case reason_t::exception:
            return "exception";
    }
    return "unknown";
}

} // namespace objstore
