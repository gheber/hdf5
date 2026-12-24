#pragma once

#include <functional>
#include "objstore/s3_store.hpp"

using put_t =
    std::function<void(objstore::immutable_kind_t, const std::string &, std::span<const std::byte>)>;
void upload(const objstore::s3_store_config_t &config, const std::function<void(const put_t &)> &copy);
