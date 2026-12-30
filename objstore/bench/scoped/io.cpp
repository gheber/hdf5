#include "scoped.hpp"

namespace scoped {
std::string
format_counts(const io_counts_t &c)
{
    std::string           out;
    constexpr const char *names[] = {"pack", "node", "commit"};
    for (unsigned i = 0; i < 3; ++i) {
        const auto &n    = c.k[i];
        auto        emit = [&](const char *field, u64 value) {
            out += std::string("io.") + names[i] + '.' + field + '=' + std::to_string(value) + '\n';
        };
        emit("put_calls", n.put_calls);
        emit("put_bytes", n.put_bytes);
        emit("created", n.created);
        emit("created_bytes", n.created_bytes);
        emit("get_calls", n.get_calls);
        emit("get_bytes", n.get_bytes);
        emit("range_calls", n.range_calls);
        emit("range_bytes", n.range_bytes);
        emit("stat_calls", n.stat_calls);
    }
    return out;
}

result_t<put_receipt_t>
counting_store_t::put_immutable(immutable_kind_t k, std::string_view id, view_t d)
{
    auto &n = counts.of(k);
    ++n.put_calls;
    n.put_bytes += d.size();
    auto r = in_.put_immutable(k, id, d);
    if (r && r->created) {
        ++n.created;
        n.created_bytes += d.size();
    }
    return r;
}

result_t<object_meta_t>
counting_store_t::stat_immutable(immutable_kind_t k, std::string_view id)
{
    ++counts.of(k).stat_calls;
    return in_.stat_immutable(k, id);
}

result_t<bytes_t>
counting_store_t::get_immutable(immutable_kind_t k, std::string_view id, u64 max)
{
    auto &n = counts.of(k);
    ++n.get_calls;
    auto r = in_.get_immutable(k, id, max);
    if (r)
        n.get_bytes += r->size();
    return r;
}

result_t<void>
counting_store_t::get_immutable_range(immutable_kind_t k, std::string_view id, u64 off,
                                      std::span<std::byte> out)
{
    auto &n = counts.of(k);
    ++n.range_calls;
    auto r = in_.get_immutable_range(k, id, off, out);
    if (r)
        n.range_bytes += out.size();
    return r;
}

namespace {
bool
general_fault(fault_t kind)
{
    return kind == fault_t::fail_io || kind == fault_t::fail_not_found;
}

std::unexpected<objstore::error_t>
injected(fault_t kind)
{
    auto code = kind == fault_t::fail_not_found ? errc_t::not_found
                : kind == fault_t::short_read   ? errc_t::short_object
                                                : errc_t::io_error;
    return std::unexpected(objstore::error_t{code, "injected store fault"});
}
} // namespace

result_t<put_receipt_t>
fault_store_t::put_immutable(immutable_kind_t k, std::string_view id, view_t d)
{
    const bool hit = tick(general_fault(kind) || kind == fault_t::lost_reply);
    if (hit && kind != fault_t::lost_reply)
        return injected(kind);
    auto r = in_.put_immutable(k, id, d);
    if (hit && r)
        return injected(kind);
    return r;
}

result_t<object_meta_t>
fault_store_t::stat_immutable(immutable_kind_t k, std::string_view id)
{
    const bool hit = tick(general_fault(kind) || kind == fault_t::size_lie);
    if (hit && kind != fault_t::size_lie)
        return injected(kind);
    auto r = in_.stat_immutable(k, id);
    if (hit && r)
        ++r->size;
    return r;
}

result_t<bytes_t>
fault_store_t::get_immutable(immutable_kind_t k, std::string_view id, u64 max)
{
    const bool hit = tick(general_fault(kind) || kind == fault_t::short_read || kind == fault_t::flip_bit);
    if (hit && kind != fault_t::flip_bit)
        return injected(kind);
    auto r = in_.get_immutable(k, id, max);
    if (hit && r && !r->empty())
        r->front() ^= std::byte{1};
    return r;
}

result_t<void>
fault_store_t::get_immutable_range(immutable_kind_t k, std::string_view id, u64 off, std::span<std::byte> out)
{
    const bool hit = tick(general_fault(kind) || kind == fault_t::short_read ||
                          (kind == fault_t::flip_bit && !out.empty()));
    if (hit && kind != fault_t::flip_bit)
        return injected(kind);
    auto r = in_.get_immutable_range(k, id, off, out);
    if (hit && r)
        out.front() ^= std::byte{1};
    return r;
}
} // namespace scoped
