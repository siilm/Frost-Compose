#include "core/datapack.hpp"
#include "core/json_mini.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace fc::datapack {
namespace {
namespace fs = std::filesystem;
using Path = fs::path;
void require(bool ok, const char* message = "Malformed metadata") {
    if (!ok) throw std::runtime_error(message);
}

struct Value {
    char kind{};
    std::string text;
    std::map<std::string, Value> fields;
    std::vector<Value> items;
    const Value& get(const char* key, char type = '"') const {
        const auto it = fields.find(key);
        require(it != fields.end() && it->second.kind == type, "Missing or mistyped field");
        return it->second;
    }
    const std::string& str(const char* key) const { return get(key).text; }
};

// The three metadata formats use objects, arrays, strings and unsigned integers only.
struct Reader {
    std::string_view input;
    size_t i = 0;
    char peek() {
        while (i < input.size() && std::string_view(" \t\n\r").find(input[i]) != std::string_view::npos) ++i;
        return i < input.size() ? input[i] : 0;
    }
    bool take(char c) {
        if (peek() != c) return false;
        ++i;
        return true;
    }
    std::string string() {
        std::string value;
        const auto begin = i;
        require(json::detail::parse_string(input, i, value));
        for (size_t j = begin + 1; j < i - 1; ++j) {
            require(static_cast<unsigned char>(input[j]) >= 32);
            if (input[j] == '\\') require(std::string_view("\"\\/bfnrtu").find(input[++j]) != std::string_view::npos);
        }
        return value;
    }
    Value parse(unsigned depth = 0) {
        require(depth < 8);
        Value v{peek()};
        if (take('{')) {
            if (!take('}')) {
                do {
                    require(peek() == '"');
                    auto key = string();
                    require(take(':'));
                    require(v.fields.emplace(key, parse(depth + 1)).second, "Duplicate JSON property");
                } while (take(','));
                require(take('}'));
            }
        } else if (take('[')) {
            if (!take(']')) {
                do {
                    require(v.items.size() < 1024);
                    v.items.push_back(parse(depth + 1));
                } while (take(','));
                require(take(']'));
            }
        } else if (v.kind == '"') v.text = string();
        else {
            v.kind = 'n';
            size_t begin = i;
            while (i < input.size() && input[i] >= '0' && input[i] <= '9') ++i;
            require(i > begin && (i == begin + 1 || input[begin] != '0'));
            v.text = input.substr(begin, i - begin);
        }
        if (!depth) { peek(); require(i == input.size()); }
        return v;
    }
};

void plain(const Path& path, bool directory = false) {
    const DWORD a = GetFileAttributesW(path.c_str());
    require(a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_REPARSE_POINT) &&
            !!(a & FILE_ATTRIBUTE_DIRECTORY) == directory, "Missing or redirected path");
}

struct Hash {
    BCRYPT_HASH_HANDLE handle = nullptr;
    Hash() { require(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &handle, nullptr, 0, nullptr, 0, 0) == 0, "SHA-256 unavailable"); }
    ~Hash() { BCryptDestroyHash(handle); }
    void update(char* bytes, size_t n) {
        require(BCryptHashData(handle, reinterpret_cast<PUCHAR>(bytes), static_cast<ULONG>(n), 0) == 0, "Hash failed");
    }
    std::string finish() {
        UCHAR buf[32]{};
        require(BCryptFinishHash(handle, buf, sizeof(buf), 0) == 0, "Hash failed");
        const char* digits = "0123456789abcdef";
        std::string out;
        for (auto b : buf) { out += digits[b >> 4]; out += digits[b & 15]; }
        return out;
    }
};

Value read(const Path& path, size_t max_size, const std::string& digest = {}) {
    plain(path);
    const auto size = fs::file_size(path);
    require(size && size <= max_size, "Invalid metadata length");
    std::string bytes(size, '\0');
    std::ifstream file(path, std::ios::binary);
    require(file.read(bytes.data(), size).good() && file.peek() == EOF, "Metadata read failed");
    if (!digest.empty()) {
        Hash hash;
        hash.update(bytes.data(), size);
        require(hash.finish() == digest, "Manifest digest mismatch");
    }
    require(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(size), nullptr, 0) > 0);
    return Reader{bytes}.parse();
}

bool hex(const std::string& s, size_t n = 64) {
    return s.size() == n && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}
std::string lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}
bool token(const std::string& s) {
    constexpr std::string_view chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    return !s.empty() && s.size() <= 96 && chars.find(s[0]) < 62 && s.back() != '.' && s.find_first_not_of(chars) == std::string::npos;
}
void validate_path(const std::string& s) {
    require(!s.empty() && s.size() <= 200 && std::count(s.begin(), s.end(), '/') < 8);
    size_t start = 0;
    for (;;) {
        auto end = s.find('/', start);
        const auto part = lower(s.substr(start, end - start));
        require(token(part), "Noncanonical payload path");
        if (!start) require(part != "core" && part != "data" && part != "patch" && part != "datapack.json");
        const auto base = part.substr(0, part.find('.'));
        require(base != "con" && base != "prn" && base != "aux" && base != "nul" &&
            !(base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt")) && base[3] >= '0' && base[3] <= '9'));
        if (end == std::string::npos) break;
        start = end + 1;
    }
}
std::array<unsigned, 3> version(std::string_view s) {
    std::array<unsigned, 3> v{};
    for (size_t k = 0; k < v.size(); ++k) {
        auto end = s.find('.');
        require((end == std::string_view::npos) == (k == 2));
        auto t = s.substr(0, end);
        require(!t.empty() && t.size() <= 6 && (t.size() == 1 || t.front() != '0'));
        auto r = std::from_chars(t.data(), t.data() + t.size(), v[k]);
        require(r.ec == std::errc{} && r.ptr == t.data() + t.size());
        if (k != 2) s.remove_prefix(end + 1);
    }
    return v;
}

bool same_directory(const Path& link, const Path& target) {
    auto identify = [](const Path& path, BY_HANDLE_FILE_INFORMATION& info) {
        HANDLE dir = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (dir == INVALID_HANDLE_VALUE) return false;
        bool ok = GetFileInformationByHandle(dir, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        CloseHandle(dir);
        return ok;
    };
    BY_HANDLE_FILE_INFORMATION a{}, b{};
    return identify(link, a) && identify(target, b) && (a.nFileIndexHigh || a.nFileIndexLow) &&
        a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
}

void payload(const Path& dir, const Value& manifest, const Path* assets = nullptr) {
    std::set<std::string> mounts;
    if (assets) mounts = {"Core", "Data", "Patch"};
    const auto& files = manifest.get("files", '[').items;
    require(!files.empty() && files.size() <= 128);
    std::map<std::string, const Value*> expected;
    std::set<std::string> names, dirs;
    unsigned hosts = 0;
    for (const auto& f : files) {
        const auto& name = f.str("path");
        validate_path(name);
        require(f.fields.size() == 4 && names.insert(lower(name)).second && token(f.str("role")) && hex(f.str("sha256")));
        if (f.str("role") == "host_executable") {
            require(name == manifest.str("host_exe") && name.find('/') == std::string::npos && lower(name).ends_with(".exe"));
            ++hosts;
        }
        expected.emplace(name, &f);
        for (auto p = name.find('/'); p != std::string::npos; p = name.find('/', p + 1)) dirs.insert(name.substr(0, p));
    }
    require(hosts == 1, "Expected one host");
    std::vector<Path> stack{dir};
    std::vector<char> buf(1 << 20);
    uint64_t remaining = 8ull << 30;
    while (!stack.empty()) {
        Path parent = stack.back(); stack.pop_back();
        for (const auto& item : fs::directory_iterator(parent)) {
            const auto& path = item.path();
            auto key = path.lexically_relative(dir).generic_string();
            if (mounts.erase(key)) {
                const DWORD attr = GetFileAttributesW(path.c_str());
                require(attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) &&
                        (attr & FILE_ATTRIBUTE_DIRECTORY) && same_directory(path, *assets / key), "Incorrect asset mount");
                continue;
            }
            if (dirs.contains(key)) { plain(path, true); stack.push_back(path); continue; }
            plain(path);
            if (!assets && key == "datapack.json") continue;
            auto it = expected.find(key);
            require(it != expected.end(), "Undeclared payload");
            const auto& f = *it->second;
            auto bytes = fs::file_size(path);
            require(bytes && bytes <= remaining && std::to_string(bytes) == f.get("size", 'n').text, "Payload size mismatch");
            remaining -= bytes;
            Hash hash;
            std::ifstream input(path, std::ios::binary);
            while (bytes) {
                auto n = std::min<uint64_t>(buf.size(), bytes);
                require(input.read(buf.data(), n).good(), "Payload read failed");
                hash.update(buf.data(), n);
                bytes -= n;
            }
            require(input.peek() == EOF && hash.finish() == f.str("sha256"), "Payload digest mismatch");
            expected.erase(it);
        }
    }
    require(mounts.empty(), "Missing asset mount");
    require(expected.empty(), "Missing payload");
}
} // namespace

bool verify_workspace(const Snapshot& pack, const Path& work, const Path& assets, std::string& error) {
    try {
        plain(pack.state / "runtime", true);
        const auto expected_work = (pack.state / "runtime" / pack.generation).lexically_normal();
        require(_wcsicmp(work.lexically_normal().c_str(), expected_work.c_str()) == 0,
                "Unexpected workspace location");
        plain(work, true);
        auto manifest = read(pack.executable.parent_path() / "datapack.json", 262144, pack.manifest_hash);
        payload(work, manifest, &assets);
        return true;
    } catch (const std::exception& ex) { error = ex.what(); return false; }
}

bool verify(const Path& binary_dir, const Path& installation, const Path& assets, bool dev, Snapshot& result,
            std::string& error, bool running_copy) {
    try {
        auto root = binary_dir;
        if (_wcsicmp(root.filename().c_str(), L"bin") == 0 || _wcsicmp(root.filename().c_str(), L"build") == 0)
            root = root.parent_path();
        const auto state = root / "state" / (dev ? "v3-dev" : "v3");
        const auto storage = root / (dev ? "datapacks-v3-dev" : "datapacks-v3");
        plain(root / "state", true); plain(state, true); plain(storage, true);
        auto record = read(state / "installed_datapack.json", 4096);
        require(record.fields.size() == 2 && hex(record.str("generation"), 32) && hex(record.str("archive_sha256")));
        const auto dir = storage / record.str("generation");
        plain(dir, true);
        if (!running_copy)
            require(_wcsicmp(dir.c_str(), fs::absolute(installation).lexically_normal().c_str()) == 0, "Inactive installation");
        auto catalog = read(state / "official_datapack_releases_v3.json", 1048576);
        std::map<std::string, std::string> releases;
        for (const auto& row : catalog.items) {
            require(row.fields.size() == 2 && hex(row.str("archive_sha256")) && hex(row.str("manifest_sha256")) &&
                releases.emplace(row.str("archive_sha256"), row.str("manifest_sha256")).second, "Invalid release catalog");
        }
        const auto release = releases.find(record.str("archive_sha256"));
        require(release != releases.end(), "Untrusted release");
        auto m = read(dir / "datapack.json", 262144, release->second);
        if (m.fields.contains("name")) m.str("name");
        require(m.fields.size() == 10 + m.fields.count("name") && m.get("schema_version", 'n').text == "3" &&
            m.str("format") == "fc-bf1-offline-datapack" && m.str("target_game") == "bf1" &&
            token(m.str("id")) && token(m.str("host_profile")) && m.str("target_game_build") == "5161504" &&
            version(m.str("min_framework_version")) <= version("0.3.0"), "Unsupported manifest");
        version(m.str("version"));
        plain(assets / "bf1.exe");
        for (auto name : {"Core", "Data", "Patch"}) plain(assets / name, true);
        require(read(assets / "version.json", 65536).str("build") == m.str("target_game_build"), "Asset build mismatch");
        result = {dir / m.str("host_exe"), state, record.str("generation"), m.str("host_profile"), m.str("target_game_build"), m.str("version"), release->second};
        if (running_copy) {
            if (!verify_workspace(result, installation, assets, error)) return false;
            result.executable = installation / m.str("host_exe");
        } else {
            payload(dir, m);
            for (const auto& f : m.get("files", '[').items) result.files.emplace_back(f.str("path"));
        }
        return true;
    } catch (const std::exception& ex) { error = ex.what(); return false; }
}
} // namespace fc::datapack
