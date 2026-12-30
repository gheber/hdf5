#include <charconv>
#include <iostream>
#include <string_view>

#include "objstore/s3_store.hpp"
#include "scoped.hpp"

namespace {
scoped::u64
number(std::string_view text)
{
    scoped::u64 value;
    const auto  end      = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end)
        throw std::invalid_argument("expected unsigned decimal integer");
    return value;
}
} // namespace

int
main(int argc, char **argv)
try {
    using namespace scoped;
    const std::string_view mode  = argc > 1 ? argv[1] : "";
    const bool             local = mode == "--loopback";
    if (!((local && argc == 9) || (mode == "--aws" && argc == 8))) {
        std::cerr
            << "usage: scoped-remote (--aws | --loopback PORT) BUCKET REGION LINEAGE ROOT OFFSET LENGTH\n";
        return 2;
    }
    s3_store_config_t cfg;
    if (local) {
        const auto port = number(argv[2]);
        if (!port || port > 65535)
            throw std::invalid_argument("invalid loopback port");
        cfg.loopback_port = static_cast<unsigned>(port);
    }
    const auto args            = argv + (local ? 3 : 2);
    cfg.bucket                 = args[0];
    cfg.region                 = args[1];
    cfg.lineage_prefix         = args[2];
    cfg.external_prefix        = cfg.lineage_prefix + "-external";
    cfg.check_pack_size_on_get = true;
    const auto root            = take(parse_hex64(args[3]));
    const auto offset          = number(args[4]);
    const auto length          = number(args[5]);

    // Pass the native store directly: the counting decorator loses checked range dispatch.
    auto             store = take(s3_store_t::open(cfg));
    reader_options_t options;
    options.range_confirms_size = true; // s3_store_t checks 206 and the exact Content-Range total
    reader_t   reader(*store, options);
    const auto data = reader.read(root, offset, length);
    if (!data.empty())
        std::cout.write(reinterpret_cast<const char *>(data.data()), data.size());
    if (!std::cout.flush())
        throw std::runtime_error("stdout write failed");
    return 0;
}
catch (const std::exception &e) {
    std::cerr << "scoped-remote: " << e.what() << '\n';
    return 1;
}
