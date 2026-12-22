#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#include "objstore_vfd.h"
#include "test_binding.hpp"
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
#include "native_hooks.hpp"
#endif

extern "C" int smoke_run(const char *root, const char *external, const char *path, const char *journal);

extern "C" int
smoke_genesis(const char *root, const char *external, const char *path)
try {
    using namespace objstore;
    std::ifstream          input(path, std::ios::binary);
    std::vector<std::byte> bytes(std::filesystem::file_size(path));
    if (bytes.empty() || !input.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
        return -1;
    auto digest = sha256(bytes);
    auto store  = local_store_t::open({root, external, true});
    if (!digest || !store)
        return -1;
    auto           journal = objstore_test::native_journal(std::filesystem::path(root).parent_path());
    genesis_spec_t spec;
    spec.branch = "main";
    spec.base   = commit_base_binding_t{"base.h5", {}, bytes.size(), *digest};
    if (create_genesis(**store, *journal, spec).status != publish_status_t::published)
        return -1;
    spec.branch = "empty";
    spec.base.reset();
    return create_genesis(**store, *journal, spec).status == publish_status_t::published ? 0 : -1;
}
catch (...) {
    return -1;
}

extern "C" int
smoke_map(const char *root, const char *external, const char *pin, haddr_t offset, int hybrid)
try {
    using namespace objstore;
    auto       store  = local_store_t::open({root, external, false}).value();
    const auto commit = read_commit(*store, pin).value();
    if (commit.page_log2 != 12 || commit.height != 2)
        return -1;
    const auto  node = read_node_with_extents(*store, format_hex64(commit.root_node_id), 12).value();
    const auto &slot = node.slots.at(offset >> 20);
    if (hybrid)
        return slot.kind == slot_kind_t::native_extent ? 0 : -1;
    if (slot.kind != slot_kind_t::child)
        return -1;
    const auto leaf = read_node(*store, format_hex64(slot.object_id)).value();
    for (const auto &entry : leaf.slots)
        if (entry.kind != slot_kind_t::page)
            return -1;
    return 0;
}
catch (...) {
    return -1;
}

int
main()
{
    namespace fs = std::filesystem;
    char dir[]   = "native-smoke-XXXXXX";
    if (!mkdtemp(dir))
        return 1;
    auto root     = fs::absolute(dir);
    auto external = root / "external";
    fs::create_directory(external);
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    auto &trace   = objstore::native_test::trace();
    trace.enabled = true;
    trace.phase   = "smoke";
#endif
    int status = smoke_run((root / "store").c_str(), external.c_str(), (external / "base.h5").c_str(),
                           (root / "journal").c_str());
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    bool pack = false, write = false, ref = false;
    for (const auto &r : trace.requests) {
        if (r.op == "put_immutable" && r.kind == objstore::immutable_kind_t::pack)
            pack |= r.receipt && !r.slices.empty() && r.slices.front().offset == 64 && r.serial != 0;
        if (r.op == "put_ref")
            ref |= r.condition && r.outcome == objstore::cas_outcome_t::ok;
    }
    for (const auto &e : trace.events)
        write |= e.op == "write" && !e.bytes.empty() && e.bytes.size() == e.length && e.result == 0;
    if (trace.lost || !pack || !write || !ref)
        status = 1;
#endif
    fs::remove_all(root);
    return status;
}
