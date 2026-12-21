#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"

extern "C" int smoke_run(const char *root, const char *external, const char *path);

extern "C" int smoke_genesis(const char *root, const char *external, const char *path)
try {
    using namespace objstore;
    std::ifstream input(path, std::ios::binary);
    std::vector<std::byte> bytes(std::filesystem::file_size(path));
    if (bytes.empty() || !input.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
        return -1;
    auto digest = sha256(bytes);
    auto store = local_store_t::open({root, external, true});
    if (!digest || !store)
        return -1;
    genesis_spec_t spec;
    spec.branch = "main";
    spec.base = commit_base_binding_t{"base.h5", {}, bytes.size(), *digest};
    if (create_genesis(**store, spec).status != publish_status_t::published)
        return -1;
    spec.branch = "empty";
    spec.base.reset();
    return create_genesis(**store, spec).status == publish_status_t::published ? 0 : -1;
}
catch (...) {
    return -1;
}

int main()
{
    namespace fs = std::filesystem;
    char dir[] = "native-smoke-XXXXXX";
    if (!mkdtemp(dir))
        return 1;
    auto root = fs::absolute(dir);
    auto external = root / "external";
    fs::create_directory(external);
    int status = smoke_run((root / "store").c_str(), external.c_str(), (external / "base.h5").c_str());
    fs::remove_all(root);
    return status;
}
