#include <charconv>
#include <filesystem>
#include <iostream>
#include <string_view>

#include "objstore/local_store.hpp"
#include "scoped.hpp"

namespace {
using namespace scoped;

u64
number(std::string_view text)
{
    u64        value;
    const auto end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end)
        throw std::invalid_argument("expected unsigned decimal integer: " + std::string(text));
    return value;
}

bytes_t
input()
{
    bytes_t                      data;
    std::array<std::byte, 65536> buf;
    do {
        std::cin.read(reinterpret_cast<char *>(buf.data()), buf.size());
        data.insert(data.end(), buf.begin(), buf.begin() + std::cin.gcount());
    } while (std::cin);
    if (std::cin.bad() || !std::cin.eof())
        throw std::runtime_error("stdin read failed");
    return data;
}
} // namespace

int
main(int argc, char **argv)
try {
    using namespace scoped;
    const std::string_view cmd = argc > 2 ? argv[2] : "";
    if (!((argc == 5 && (cmd == "write" || cmd == "truncate")) ||
          (argc == 6 && (cmd == "punch" || cmd == "read")) || (argc == 4 && cmd == "verify"))) {
        std::cerr << "usage: scoped STORE write ROOT OFFSET <input\n"
                     "       scoped STORE truncate ROOT SIZE\n"
                     "       scoped STORE punch ROOT OFFSET LENGTH\n"
                     "       scoped STORE read ROOT OFFSET LENGTH >output\n"
                     "       scoped STORE verify ROOT\n"
                     "Use - for the initial parent.\n";
        return 2;
    }

    const bool              reading = cmd == "read" || cmd == "verify";
    std::optional<sha256_t> root;
    if (reading || std::string_view(argv[3]) != "-")
        root = take(parse_hex64(argv[3]));
    const auto offset = argc >= 5 ? number(argv[4]) : 0;
    const auto length = argc == 6 ? number(argv[5]) : 0;

    const std::filesystem::path base(argv[1]);
    if (!reading)
        std::filesystem::create_directories(base / "external");
    auto             local = take(reading ? local_store_t::open_immutable_reader(base / "lineage")
                                          : local_store_t::open({base / "lineage", base / "external"}));
    counting_store_t store(*local);
    reader_t         reader(store);
    if (cmd == "read") {
        const auto data = reader.read(*root, offset, length);
        if (!data.empty())
            std::cout.write(reinterpret_cast<const char *>(data.data()), data.size());
    }
    else if (cmd == "verify") {
        const auto result = reader.verify_deep(*root);
        std::cerr << "verify.packs=" << result.packs << "\nverify.pages=" << result.pages
                  << "\nverify.bytes=" << result.bytes << '\n';
    }
    else {
        const auto op = cmd == "write"      ? op_t::w(offset, input())
                        : cmd == "truncate" ? op_t::t(offset)
                                            : op_t::p(offset, length);
        writer_t   writer(store, reader);
        const auto result = writer.commit(root, std::span(&op, 1));
        std::cout << hex(result.root) << '\n';
    }
    std::cerr << format_counts(store.counts);
    if (!std::cout.flush())
        throw std::runtime_error("stdout write failed");
    return 0;
}
catch (const std::exception &e) {
    std::cerr << "scoped: " << e.what() << '\n';
    return 1;
}
