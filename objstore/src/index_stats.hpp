#pragma once

#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#include "objstore/engine.hpp"

namespace objstore {

inline bool
index_stats_enabled() noexcept
{
    const auto *value = std::getenv("HDF5_OBJSTORE_INDEX_STATS");
    return value && std::string_view(value) == "1";
}

// Shared by the plug-in and native transaction adapter. No allocation or exceptions on close.
// Space for the existing fields and >360 counters at 20 digits each, punctuation and keys.
class stats_line_t {
    std::array<char, 12288> buffer_;
    char                   *out_ = buffer_.data();
    bool                    ok_  = true;

    void
    number(std::uint64_t value) noexcept
    {
        auto [end, ec] = std::to_chars(out_, buffer_.data() + buffer_.size(), value);
        ok_ &= ec == std::errc{};
        out_ = end;
    }

    void
    key(std::string_view name) noexcept
    {
        if (out_[-1] != '{')
            put(",");
        put("\"");
        put(name);
        put("\":");
    }

    void
    array(std::string_view name, std::span<const std::uint64_t> values) noexcept
    {
        key(name);
        put("[");
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i)
                put(",");
            number(values[i]);
        }
        put("]");
    }

  public:
    stats_line_t() noexcept
    {
        put("{");
    }

    void
    put(std::string_view text) noexcept
    {
        if (text.size() > static_cast<std::size_t>(buffer_.data() + buffer_.size() - out_)) {
            ok_ = false;
            return;
        }
        out_ = std::copy(text.begin(), text.end(), out_);
    }

    void
    field(std::string_view name, std::optional<std::uint64_t> value) noexcept
    {
        key(name);
        if (value)
            number(*value);
        else
            put("null");
    }

    void
    finish(const session_t &session) noexcept
    {
        if (const auto *s = session.index_stats()) {
            key("index");
            put("{");
            field("page_size", session.page_size());
            array("lookups", s->lookups);
            array("misses", s->misses);
            array("shared_hits", s->shared_hits);
            array("shared_bytes", s->shared_bytes);
            array("store_reads", s->store_reads);
            array("store_bytes", s->store_bytes);
            array("rebuild_reads", s->rebuild_reads);
            array("rebuild_bytes", s->rebuild_bytes);
            array("fetch_depth", s->fetch_depth);
            field("distinct_regions", s->distinct_regions);
            field("extent_regions", s->extent_regions);
            field("regions_truncated", s->regions_truncated);
            array("mapped_pages", s->mapped_pages);
            array("cache_nodes", s->cache_nodes);
            array("cache_bytes", s->cache_bytes);
            array("rewritten_nodes", s->rewritten_nodes);
            array("serialized_bytes", s->serialized_bytes);
            put("}");
        }
        put("}\n");
        if (ok_) {
            std::fwrite(buffer_.data(), 1, static_cast<std::size_t>(out_ - buffer_.data()), stderr);
            std::fflush(stderr);
        }
    }
};

} // namespace objstore
