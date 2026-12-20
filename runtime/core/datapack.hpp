#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace fc::datapack {

struct Snapshot {
    std::filesystem::path executable;
    std::filesystem::path state;
    std::string generation;
    std::string profile;
    std::string build;
    std::string version;
    std::string manifest_hash;
    std::vector<std::filesystem::path> files;
};

bool verify(const std::filesystem::path& binary_dir, const std::filesystem::path& installation,
            const std::filesystem::path& assets, bool dev, Snapshot& result, std::string& error,
            bool running_copy = false);

bool verify_workspace(const Snapshot& pack, const std::filesystem::path& work,
                      const std::filesystem::path& assets, std::string& error);

} // namespace fc::datapack
