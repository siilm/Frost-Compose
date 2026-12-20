#include "core/external_asset.hpp"
#include "core/conflict_solver.hpp"
#include "core/install_root.hpp"
#include "core/json_mini.hpp"
#include "core/mod_audit.hpp"
#include "core/mod_state.hpp"

#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace fc::assets {

namespace {

namespace fs = std::filesystem;

constexpr size_t   kStreamChunkBytes = 1024u * 1024u; /* 1 MiB constant streaming buffer */
constexpr uint64_t kMaxManifestBytes = 256u * 1024u;

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string filename_utf8(const fs::path& path) {
    const auto bytes = path.filename().u8string();
    return {bytes.begin(), bytes.end()};
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string bytes_to_hex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(len * 2u, '0');
    for (size_t i = 0; i < len; ++i) {
        out[i * 2u]      = kHex[(data[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = kHex[data[i] & 0x0Fu];
    }
    return out;
}

bool hex_to_bytes32(std::string_view hex, uint8_t out[32]) {
    if (!is_valid_sha256_hex(hex)) return false;
    auto nib = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        return static_cast<uint8_t>(c - 'a' + 10);
    };
    for (size_t i = 0; i < 32; ++i) {
        out[i] = static_cast<uint8_t>((nib(hex[i * 2u]) << 4) | nib(hex[i * 2u + 1u]));
    }
    return true;
}

bool has_reparse_point(const fs::path& p) {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_le64(const uint8_t* p) {
    return static_cast<uint64_t>(read_le32(p)) |
           (static_cast<uint64_t>(read_le32(p + 4)) << 32);
}

void write_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void write_le32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void write_le64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

class WinHandle {
public:
    explicit WinHandle(HANDLE h = INVALID_HANDLE_VALUE) : h_(h) {}
    ~WinHandle() { reset(); }
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
    HANDLE get() const noexcept { return h_; }
    bool valid() const noexcept { return h_ != INVALID_HANDLE_VALUE && h_ != nullptr; }
    void reset(HANDLE h = INVALID_HANDLE_VALUE) {
        if (valid()) CloseHandle(h_);
        h_ = h;
    }
private:
    HANDLE h_;
};

bool seek_abs(HANDLE h, uint64_t offset) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != FALSE;
}

bool read_exact_win(HANDLE h, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t rem = len;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(rem, static_cast<size_t>(1u << 24)));
        DWORD got = 0;
        if (!ReadFile(h, p, chunk, &got, nullptr) || got == 0) return false;
        p += got;
        rem -= got;
    }
    return true;
}

bool write_exact_win(HANDLE h, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t rem = len;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(rem, static_cast<size_t>(1u << 24)));
        DWORD sent = 0;
        if (!WriteFile(h, p, chunk, &sent, nullptr) || sent != chunk) return false;
        p += sent;
        rem -= sent;
    }
    return true;
}

class StreamSha256 {
public:
    StreamSha256() = default;
    ~StreamSha256() { cleanup(); }

    bool init() {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
        DWORD obj_len = 0, got = 0;
        if (BCryptGetProperty(alg_, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &got, 0) < 0) {
            cleanup();
            return false;
        }
        obj_.resize(obj_len);
        if (BCryptCreateHash(alg_, &hash_, obj_.data(), obj_len, nullptr, 0, 0) < 0) {
            cleanup();
            return false;
        }
        return true;
    }

    bool update(const void* data, size_t len) {
        if (len == 0) return true;
        if (!hash_) return false;
        const auto* p = static_cast<const uint8_t*>(data);
        size_t rem = len;
        while (rem > 0) {
            const ULONG chunk = static_cast<ULONG>((std::min)(rem, static_cast<size_t>(1u << 24)));
            if (BCryptHashData(hash_, const_cast<PUCHAR>(p), chunk, 0) < 0) return false;
            p += chunk;
            rem -= chunk;
        }
        return true;
    }

    bool finish(uint8_t out_digest[32], std::string& out_hex) {
        if (!hash_) return false;
        const NTSTATUS st = BCryptFinishHash(hash_, out_digest, 32, 0);
        cleanup();
        if (st < 0) return false;
        out_hex = bytes_to_hex(out_digest, 32);
        return true;
    }

private:
    void cleanup() {
        if (hash_) { BCryptDestroyHash(hash_); hash_ = nullptr; }
        if (alg_) { BCryptCloseAlgorithmProvider(alg_, 0); alg_ = nullptr; }
    }
    BCRYPT_ALG_HANDLE    alg_ = nullptr;
    BCRYPT_HASH_HANDLE   hash_ = nullptr;
    std::vector<uint8_t> obj_;
};

/* Standard IEEE 802.3 CRC-32 for ZIP archive generation */
uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    static std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return ~c;
}

bool extract_u64_param(std::string_view json, std::string_view key, uint64_t& out) {
    std::string raw;
    if (!fc::json::extract_raw_param(json, key, raw)) return false;
    const std::string t = trim_ascii(raw);
    if (t.empty() || t[0] == '-') return false;
    uint64_t v = 0;
    for (char c : t) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - digit) / 10u) return false;
        v = v * 10u + digit;
    }
    out = v;
    return true;
}

bool parse_files_array_json(std::string_view raw_arr,
                            std::vector<ExternalAssetFileEntry>& out_files,
                            std::string& err) {
    out_files.clear();
    size_t i = 0;
    fc::json::detail::skip_ws(raw_arr, i);
    if (i >= raw_arr.size() || raw_arr[i++] != '[') {
        err = "fcasset.json files must be a JSON array";
        return false;
    }
    fc::json::detail::skip_ws(raw_arr, i);
    while (i < raw_arr.size() && raw_arr[i] != ']') {
        std::string obj_raw;
        if (!fc::json::detail::skip_value(raw_arr, i, obj_raw) || obj_raw.empty() || obj_raw.front() != '{') {
            err = "fcasset.json files entry must be a JSON object";
            return false;
        }
        ExternalAssetFileEntry fe{};
        if (!fc::json::extract_string_param(obj_raw, "file", fe.file) ||
            !is_valid_asset_token(fe.file) ||
            to_lower_ascii(fe.file) == "fcasset.json" ||
            to_lower_ascii(fe.file) == "asset.json") {
            err = "fcasset.json files entry has invalid file name";
            return false;
        }
        if (!extract_u64_param(obj_raw, "size", fe.size) || fe.size == 0) {
            err = "fcasset.json files entry requires positive size";
            return false;
        }
        if (!fc::json::extract_string_param(obj_raw, "sha256", fe.sha256)) {
            err = "fcasset.json files entry missing sha256";
            return false;
        }
        fe.sha256 = to_lower_ascii(trim_ascii(fe.sha256));
        if (!is_valid_sha256_hex(fe.sha256)) {
            err = "fcasset.json files entry has invalid sha256";
            return false;
        }
        out_files.push_back(std::move(fe));
        if (out_files.size() > 15u) {
            err = "fcasset.json files exceeds maximum 15 entries";
            return false;
        }
        fc::json::detail::skip_ws(raw_arr, i);
        if (i < raw_arr.size() && raw_arr[i] == ',') {
            ++i;
            fc::json::detail::skip_ws(raw_arr, i);
        } else {
            break;
        }
    }
    if (i >= raw_arr.size() || raw_arr[i++] != ']') {
        err = "unterminated fcasset.json files array";
        return false;
    }
    fc::json::detail::skip_ws(raw_arr, i);
    if (i != raw_arr.size()) {
        err = "trailing tokens after fcasset.json files array";
        return false;
    }
    return true;
}

std::vector<ExternalAssetFileEntry> effective_manifest_files(const ExternalAssetManifest& m) {
    if (!m.files.empty()) return m.files;
    return {ExternalAssetFileEntry{m.payload_file, m.size, m.sha256}};
}

bool parse_asset_manifest_json(std::string_view raw, ExternalAssetManifest& out, std::string& err) {
    out = ExternalAssetManifest{};
    double sv = 0.0;
    if (!fc::json::extract_double_param(raw, "schema_version", sv) || static_cast<int>(sv) != 1) {
        err = "fcasset.json requires schema_version=1";
        return false;
    }
    out.schema_version = 1;
    if (!fc::json::extract_string_param(raw, "format", out.format) || out.format != "fcasset") {
        err = "fcasset.json requires format=\"fcasset\"";
        return false;
    }
    if (!fc::json::extract_string_param(raw, "asset_id", out.asset_id) ||
        !is_valid_asset_token(out.asset_id)) {
        err = "fcasset.json has invalid asset_id";
        return false;
    }
    out.asset_id = to_lower_ascii(trim_ascii(out.asset_id));

    if (!fc::json::extract_string_param(raw, "version", out.version) || !is_valid_semver(out.version)) {
        err = "fcasset.json has invalid semver version";
        return false;
    }
    if (!fc::json::extract_string_param(raw, "target_host_build", out.target_host_build) ||
        !is_valid_asset_token(out.target_host_build)) {
        err = "fcasset.json requires valid target_host_build";
        return false;
    }
    if (!fc::json::extract_string_param(raw, "payload_file", out.payload_file) ||
        !is_valid_asset_token(out.payload_file) ||
        to_lower_ascii(out.payload_file) == "fcasset.json" ||
        to_lower_ascii(out.payload_file) == "asset.json") {
        err = "fcasset.json has invalid payload_file";
        return false;
    }
    if (!extract_u64_param(raw, "size", out.size) || out.size == 0) {
        err = "fcasset.json requires positive 64-bit size";
        return false;
    }
    if (!fc::json::extract_string_param(raw, "sha256", out.sha256)) {
        err = "fcasset.json missing sha256";
        return false;
    }
    out.sha256 = to_lower_ascii(trim_ascii(out.sha256));
    if (!is_valid_sha256_hex(out.sha256)) {
        err = "fcasset.json requires 64-char lowercase hex sha256";
        return false;
    }

    std::string files_raw;
    if (fc::json::extract_raw_param(raw, "files", files_raw)) {
        const std::string trimmed = trim_ascii(files_raw);
        if (trimmed != "null") {
            if (!parse_files_array_json(trimmed, out.files, err)) return false;
            if (out.files.empty()) {
                err = "fcasset.json files array must not be empty";
                return false;
            }
            std::set<std::string> seen;
            bool has_primary = false;
            uint64_t total_sz = 0;
            for (const auto& fe : out.files) {
                const std::string low = to_lower_ascii(fe.file);
                if (!seen.insert(low).second) {
                    err = "fcasset.json files contains duplicate entry";
                    return false;
                }
                if (fe.file == out.payload_file) has_primary = true;
                if (fe.size > UINT64_MAX - total_sz) {
                    err = "fcasset.json files total size overflow";
                    return false;
                }
                total_sz += fe.size;
            }
            if (!has_primary) {
                err = "fcasset.json payload_file must exist in files";
                return false;
            }
            if (total_sz != out.size) {
                err = "fcasset.json size must equal sum of files sizes";
                return false;
            }
            const std::string expected_bundle_sha = compute_bundle_sha256(out.files);
            if (expected_bundle_sha.empty() || expected_bundle_sha != out.sha256) {
                err = "fcasset.json sha256 does not match canonical bundle digest";
                return false;
            }
        }
    }
    return true;
}

std::string serialize_asset_manifest_json(const ExternalAssetManifest& m) {
    std::ostringstream os;
    os << "{\"schema_version\":1,\"format\":\"fcasset\""
       << ",\"asset_id\":\"" << fc::json::escape(m.asset_id) << "\""
       << ",\"version\":\"" << fc::json::escape(m.version) << "\""
       << ",\"target_host_build\":\"" << fc::json::escape(m.target_host_build) << "\""
       << ",\"payload_file\":\"" << fc::json::escape(m.payload_file) << "\""
       << ",\"size\":" << m.size
       << ",\"sha256\":\"" << fc::json::escape(m.sha256) << "\"";
    if (!m.files.empty()) {
        os << ",\"files\":[";
        for (size_t i = 0; i < m.files.size(); ++i) {
            if (i > 0) os << ",";
            os << "{\"file\":\"" << fc::json::escape(m.files[i].file) << "\""
               << ",\"size\":" << m.files[i].size
               << ",\"sha256\":\"" << fc::json::escape(m.files[i].sha256) << "\"}";
        }
        os << "]";
    }
    os << "}\n";
    return os.str();
}

/* ---- File identity & NTFS USN change-detection ---- */
struct FileIdentitySnapshot {
    bool        ok = false;
    uint64_t    volume_serial = 0;
    std::string file_id_hex; /* 16-byte NTFS/ReFS FileId as 32 hex chars */
    uint64_t    file_size = 0;
    uint64_t    last_write_ft = 0;
    bool        usn_available = false;
    int64_t     usn = 0;
};

FileIdentitySnapshot capture_file_identity(const fs::path& file_path) {
    FileIdentitySnapshot snap{};
    if (has_reparse_point(file_path)) return snap;

    WinHandle h(CreateFileW(file_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!h.valid()) return snap;

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(h.get(), &bhfi)) return snap;
    if ((bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return snap;
    }

    snap.file_size = (static_cast<uint64_t>(bhfi.nFileSizeHigh) << 32) |
                     static_cast<uint64_t>(bhfi.nFileSizeLow);
    snap.last_write_ft = (static_cast<uint64_t>(bhfi.ftLastWriteTime.dwHighDateTime) << 32) |
                         static_cast<uint64_t>(bhfi.ftLastWriteTime.dwLowDateTime);

    FILE_ID_INFO id_info{};
    if (GetFileInformationByHandleEx(h.get(), FileIdInfo, &id_info, sizeof(id_info))) {
        snap.volume_serial = static_cast<uint64_t>(id_info.VolumeSerialNumber);
        snap.file_id_hex = bytes_to_hex(id_info.FileId.Identifier, sizeof(id_info.FileId.Identifier));
    } else {
        snap.volume_serial = static_cast<uint64_t>(bhfi.dwVolumeSerialNumber);
        uint8_t fallback_id[16]{};
        std::memcpy(fallback_id, &bhfi.nFileIndexLow, 4);
        std::memcpy(fallback_id + 4, &bhfi.nFileIndexHigh, 4);
        snap.file_id_hex = bytes_to_hex(fallback_id, 16);
    }

    /* Query NTFS USN directly on the file handle (no admin required for FSCTL_READ_FILE_USN_DATA). */
    alignas(8) uint8_t usn_buf[4096]{};
    DWORD bytes_ret = 0;
    if (DeviceIoControl(h.get(), FSCTL_READ_FILE_USN_DATA, nullptr, 0,
                        usn_buf, sizeof(usn_buf), &bytes_ret, nullptr) &&
        bytes_ret >= 60u) {
        const uint16_t major = read_le16(usn_buf + 4);
        if (major == 2u) {
            snap.usn = static_cast<int64_t>(read_le64(usn_buf + 24));
            snap.usn_available = true;
        } else if (major == 3u && bytes_ret >= 76u) {
            snap.usn = static_cast<int64_t>(read_le64(usn_buf + 40));
            snap.usn_available = true;
        }
    }

    snap.ok = true;
    return snap;
}

struct TrustFileRecord {
    std::string file;
    uint64_t    size = 0;
    std::string sha256;
    uint64_t    volume_serial = 0;
    std::string file_id_hex;
    uint64_t    last_write_ft = 0;
    bool        usn_available = false;
    int64_t     usn = 0;
};

struct TrustRecord {
    int                          schema_version = 2;
    std::string                  store_key;
    std::string                  asset_id;
    std::string                  version;
    std::string                  target_host_build;
    std::string                  payload_file;
    uint64_t                     size = 0;
    std::string                  sha256;
    uint64_t                     volume_serial = 0;
    std::string                  file_id_hex;
    uint64_t                     last_write_ft = 0;
    bool                         usn_available = false;
    int64_t                      usn = 0;
    std::vector<TrustFileRecord> files; /* schema_version == 3 multi-file bundle trust */
    std::string                  record_sha256;
};

std::string compute_trust_record_digest(const TrustRecord& r) {
    std::ostringstream os;
    if (r.schema_version == 3) {
        os << "fcasset-trust-v3|"
           << r.store_key << '|'
           << r.asset_id << '|' << r.version << '|' << r.target_host_build << '|'
           << r.payload_file << '|' << r.size << '|' << r.sha256;
        std::vector<TrustFileRecord> sorted = r.files;
        std::sort(sorted.begin(), sorted.end(), [](const TrustFileRecord& a, const TrustFileRecord& b) {
            return a.file < b.file;
        });
        for (const auto& f : sorted) {
            os << '|' << f.file << '|' << f.size << '|' << f.sha256 << '|'
               << f.volume_serial << '|' << f.file_id_hex << '|' << f.last_write_ft << '|'
               << (f.usn_available ? 1 : 0) << '|' << f.usn;
        }
    } else {
        os << "fcasset-trust-v2|"
           << r.store_key << '|'
           << r.asset_id << '|' << r.version << '|' << r.target_host_build << '|'
           << r.payload_file << '|' << r.size << '|' << r.sha256 << '|'
           << r.volume_serial << '|' << r.file_id_hex << '|' << r.last_write_ft << '|'
           << (r.usn_available ? 1 : 0) << '|' << r.usn;
    }
    const std::string payload = os.str();
    uint8_t digest[32]{};
    std::string hex;
    fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), digest, hex);
    return hex;
}

std::string serialize_trust_record(const TrustRecord& r) {
    std::ostringstream os;
    os << "{\"schema_version\":" << r.schema_version
       << ",\"store_key\":\"" << fc::json::escape(r.store_key) << "\""
       << ",\"asset_id\":\"" << fc::json::escape(r.asset_id) << "\""
       << ",\"version\":\"" << fc::json::escape(r.version) << "\""
       << ",\"target_host_build\":\"" << fc::json::escape(r.target_host_build) << "\""
       << ",\"payload_file\":\"" << fc::json::escape(r.payload_file) << "\""
       << ",\"size\":" << r.size
       << ",\"sha256\":\"" << fc::json::escape(r.sha256) << "\"";
    if (r.schema_version == 3) {
        os << ",\"files\":[";
        for (size_t i = 0; i < r.files.size(); ++i) {
            if (i > 0) os << ",";
            const auto& f = r.files[i];
            os << "{\"file\":\"" << fc::json::escape(f.file) << "\""
               << ",\"size\":" << f.size
               << ",\"sha256\":\"" << fc::json::escape(f.sha256) << "\""
               << ",\"volume_serial\":\"" << f.volume_serial << "\""
               << ",\"file_id_hex\":\"" << fc::json::escape(f.file_id_hex) << "\""
               << ",\"last_write_ft\":\"" << f.last_write_ft << "\""
               << ",\"usn_available\":" << (f.usn_available ? "true" : "false")
               << ",\"usn\":\"" << f.usn << "\"}";
        }
        os << "]";
    } else {
        os << ",\"volume_serial\":\"" << r.volume_serial << "\""
           << ",\"file_id_hex\":\"" << fc::json::escape(r.file_id_hex) << "\""
           << ",\"last_write_ft\":\"" << r.last_write_ft << "\""
           << ",\"usn_available\":" << (r.usn_available ? "true" : "false")
           << ",\"usn\":\"" << r.usn << "\"";
    }
    os << ",\"record_sha256\":\"" << fc::json::escape(r.record_sha256) << "\"}\n";
    return os.str();
}

bool parse_u64_str(std::string_view s, uint64_t& out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10u) return false;
        v = v * 10u + d;
    }
    out = v;
    return true;
}

bool parse_i64_str(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    char* endp = nullptr;
    errno = 0;
    const std::string tmp(s);
    const long long v = std::strtoll(tmp.c_str(), &endp, 10);
    if (errno != 0 || !endp || *endp != '\0') return false;
    out = static_cast<int64_t>(v);
    return true;
}

bool read_trust_record(const fs::path& trust_path, TrustRecord& out) {
    out = TrustRecord{};
    if (trust_path.empty() || has_reparse_point(trust_path)) return false;
    std::ifstream ifs(trust_path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string raw = ss.str();
    if (raw.empty() || raw.size() > 64u * 1024u) return false;

    double sv = 0.0;
    if (!fc::json::extract_double_param(raw, "schema_version", sv)) return false;
    const int schema = static_cast<int>(sv);
    if (schema != 2 && schema != 3) return false;
    out.schema_version = schema;
    if (!fc::json::extract_string_param(raw, "store_key", out.store_key) || out.store_key.empty()) return false;
    if (!fc::json::extract_string_param(raw, "asset_id", out.asset_id)) return false;
    if (!fc::json::extract_string_param(raw, "version", out.version)) return false;
    if (!fc::json::extract_string_param(raw, "target_host_build", out.target_host_build)) return false;
    if (!fc::json::extract_string_param(raw, "payload_file", out.payload_file)) return false;
    if (!extract_u64_param(raw, "size", out.size)) return false;
    if (!fc::json::extract_string_param(raw, "sha256", out.sha256)) return false;
    if (!fc::json::extract_string_param(raw, "record_sha256", out.record_sha256)) return false;

    if (schema == 2) {
        std::string vs_s, lw_s, usn_s;
        if (!fc::json::extract_string_param(raw, "volume_serial", vs_s) || !parse_u64_str(vs_s, out.volume_serial)) return false;
        if (!fc::json::extract_string_param(raw, "file_id_hex", out.file_id_hex)) return false;
        if (!fc::json::extract_string_param(raw, "last_write_ft", lw_s) || !parse_u64_str(lw_s, out.last_write_ft)) return false;
        if (!fc::json::extract_bool_param(raw, "usn_available", out.usn_available)) return false;
        if (!fc::json::extract_string_param(raw, "usn", usn_s) || !parse_i64_str(usn_s, out.usn)) return false;
    } else {
        std::string arr_raw;
        if (!fc::json::extract_raw_param(raw, "files", arr_raw)) return false;
        size_t i = 0;
        fc::json::detail::skip_ws(arr_raw, i);
        if (i >= arr_raw.size() || arr_raw[i++] != '[') return false;
        fc::json::detail::skip_ws(arr_raw, i);
        while (i < arr_raw.size() && arr_raw[i] != ']') {
            std::string obj;
            if (!fc::json::detail::skip_value(arr_raw, i, obj) || obj.empty() || obj.front() != '{') return false;
            TrustFileRecord tf{};
            std::string vs_s, lw_s, usn_s;
            if (!fc::json::extract_string_param(obj, "file", tf.file) || tf.file.empty()) return false;
            if (!extract_u64_param(obj, "size", tf.size) || tf.size == 0) return false;
            if (!fc::json::extract_string_param(obj, "sha256", tf.sha256)) return false;
            if (!fc::json::extract_string_param(obj, "volume_serial", vs_s) || !parse_u64_str(vs_s, tf.volume_serial)) return false;
            if (!fc::json::extract_string_param(obj, "file_id_hex", tf.file_id_hex)) return false;
            if (!fc::json::extract_string_param(obj, "last_write_ft", lw_s) || !parse_u64_str(lw_s, tf.last_write_ft)) return false;
            if (!fc::json::extract_bool_param(obj, "usn_available", tf.usn_available)) return false;
            if (!fc::json::extract_string_param(obj, "usn", usn_s) || !parse_i64_str(usn_s, tf.usn)) return false;
            tf.sha256 = to_lower_ascii(tf.sha256);
            tf.file_id_hex = to_lower_ascii(tf.file_id_hex);
            out.files.push_back(std::move(tf));
            if (out.files.size() > 15u) return false;
            fc::json::detail::skip_ws(arr_raw, i);
            if (i < arr_raw.size() && arr_raw[i] == ',') {
                ++i;
                fc::json::detail::skip_ws(arr_raw, i);
            } else {
                break;
            }
        }
        if (i >= arr_raw.size() || arr_raw[i++] != ']' || out.files.empty()) return false;
    }

    out.store_key = to_lower_ascii(out.store_key);
    out.asset_id = to_lower_ascii(out.asset_id);
    out.sha256 = to_lower_ascii(out.sha256);
    out.file_id_hex = to_lower_ascii(out.file_id_hex);
    out.record_sha256 = to_lower_ascii(out.record_sha256);
    return out.record_sha256 == compute_trust_record_digest(out);
}

bool write_small_file_atomic(const fs::path& target, std::string_view content) {
    if (has_reparse_point(target) || has_reparse_point(target.parent_path())) return false;
    static std::atomic<uint64_t> s_tmp_seq{1};
    const fs::path tmp = target.parent_path() / (target.filename().wstring() + L".tmp." +
                                                 std::to_wstring(GetCurrentProcessId()) + L"." +
                                                 std::to_wstring(GetCurrentThreadId()) + L"." +
                                                 std::to_wstring(s_tmp_seq.fetch_add(1, std::memory_order_relaxed)));
    WinHandle h(CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) return false;
    const bool ok = write_exact_win(h.get(), content.data(), content.size()) && FlushFileBuffers(h.get());
    h.reset();
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

fs::path resolve_effective_cache_root(const fs::path& explicit_cache_root) {
    if (!explicit_cache_root.empty()) {
        return explicit_cache_root;
    }
    fs::path moddata_root;
    std::string err;
    if (fc::state::default_moddata_root(moddata_root, err) && !moddata_root.empty()) {
        return fc::state::default_verification_cache_root(moddata_root);
    }
    return {};
}

bool ensure_cache_parent_no_reparse(const fs::path& cache_root,
                                    const std::string& store_key,
                                    const std::string& asset_id,
                                    fs::path& out_parent) {
    if (cache_root.empty() || store_key.empty() || !is_valid_asset_token(asset_id)) return false;
    if (fc::has_link_component(cache_root)) return false;
    std::error_code ec;
    fs::create_directories(cache_root, ec);
    if (ec || has_reparse_point(cache_root) || !fs::is_directory(cache_root, ec)) return false;

    const fs::path store_dir = cache_root / utf8_to_wide(store_key);
    if (has_reparse_point(store_dir)) return false;
    fs::create_directory(store_dir, ec);
    if (!fs::is_directory(store_dir, ec) || has_reparse_point(store_dir)) return false;

    const fs::path asset_dir = store_dir / utf8_to_wide(asset_id);
    if (has_reparse_point(asset_dir)) return false;
    fs::create_directory(asset_dir, ec);
    if (!fs::is_directory(asset_dir, ec) || has_reparse_point(asset_dir)) return false;

    out_parent = asset_dir;
    return true;
}

bool write_trust_record_out_of_tree(const fs::path&              cache_root,
                                    const fs::path&              shared_assets_root,
                                    const fs::path&              ver_dir,
                                    const ExternalAssetManifest& manifest) {
    if (fc::paths_overlap(cache_root, shared_assets_root)) return false;
    const std::string store_key = compute_store_identity_key(shared_assets_root);
    fs::path cache_parent;
    if (!ensure_cache_parent_no_reparse(cache_root, store_key, manifest.asset_id, cache_parent)) {
        return false;
    }

    TrustRecord tr{};
    tr.store_key = store_key;
    tr.asset_id = manifest.asset_id;
    tr.version = manifest.version;
    tr.target_host_build = manifest.target_host_build;
    tr.payload_file = manifest.payload_file;
    tr.size = manifest.size;
    tr.sha256 = manifest.sha256;

    if (manifest.files.empty()) {
        const fs::path payload_path = ver_dir / utf8_to_wide(manifest.payload_file);
        const FileIdentitySnapshot id = capture_file_identity(payload_path);
        if (!id.ok || id.file_size != manifest.size) return false;
        tr.schema_version = 2;
        tr.volume_serial = id.volume_serial;
        tr.file_id_hex = id.file_id_hex;
        tr.last_write_ft = id.last_write_ft;
        tr.usn_available = id.usn_available;
        tr.usn = id.usn;
    } else {
        tr.schema_version = 3;
        tr.files.reserve(manifest.files.size());
        for (const auto& fe : manifest.files) {
            const fs::path fp = ver_dir / utf8_to_wide(fe.file);
            const FileIdentitySnapshot id = capture_file_identity(fp);
            if (!id.ok || id.file_size != fe.size) return false;
            TrustFileRecord tf{};
            tf.file = fe.file;
            tf.size = fe.size;
            tf.sha256 = fe.sha256;
            tf.volume_serial = id.volume_serial;
            tf.file_id_hex = id.file_id_hex;
            tf.last_write_ft = id.last_write_ft;
            tf.usn_available = id.usn_available;
            tf.usn = id.usn;
            tr.files.push_back(std::move(tf));
        }
    }
    tr.record_sha256 = compute_trust_record_digest(tr);
    return write_small_file_atomic(cache_parent / utf8_to_wide(manifest.sha256 + ".json"),
                                   serialize_trust_record(tr));
}

class StoreMaintenanceLock {
public:
    StoreMaintenanceLock() = default;
    ~StoreMaintenanceLock() { release(); }
    StoreMaintenanceLock(const StoreMaintenanceLock&) = delete;
    StoreMaintenanceLock& operator=(const StoreMaintenanceLock&) = delete;

    bool acquire(const fs::path& shared_assets_root, std::string& out_error) {
        release();
        std::error_code ec;
        fs::create_directories(shared_assets_root, ec);
        if (ec || has_reparse_point(shared_assets_root)) {
            out_error = "External asset store root is linked or unavailable";
            return false;
        }
        const std::string store_key = compute_store_identity_key(shared_assets_root);
        const std::wstring mtx_name = L"Local\\FC_AssetStoreMaint_" + utf8_to_wide(store_key);
        mutex_ = CreateMutexW(nullptr, FALSE, mtx_name.c_str());
        if (!mutex_) {
            out_error = "Cannot create external asset store maintenance mutex";
            return false;
        }
        const DWORD wr = WaitForSingleObject(mutex_, 0);
        if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) {
            CloseHandle(mutex_);
            mutex_ = nullptr;
            out_error = "External asset store busy";
            return false;
        }
        mutex_owned_ = true;

        const fs::path lock_path = shared_assets_root / L".maintenance.lock";
        if (has_reparse_point(lock_path)) {
            release();
            out_error = "External asset store maintenance lock is a reparse point";
            return false;
        }
        file_ = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (file_ == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file_, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
            info.nNumberOfLinks != 1) {
            release();
            out_error = "External asset store busy, linked or unavailable";
            return false;
        }
        return true;
    }

    void release() noexcept {
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
        if (mutex_) {
            if (mutex_owned_) ReleaseMutex(mutex_);
            CloseHandle(mutex_);
            mutex_ = nullptr;
            mutex_owned_ = false;
        }
    }

private:
    HANDLE mutex_ = nullptr;
    bool   mutex_owned_ = false;
    HANDLE file_ = INVALID_HANDLE_VALUE;
};

bool read_store_consumers(const fs::path& shared_assets_root, std::vector<fs::path>& out_dirs, bool& out_corrupt) {
    out_dirs.clear();
    out_corrupt = false;
    const fs::path reg_path = shared_assets_root / L".store_consumers.json";
    std::error_code ec;
    if (!fs::exists(reg_path, ec)) return true;
    if (has_reparse_point(reg_path) || !fs::is_regular_file(reg_path, ec)) {
        out_corrupt = true;
        return false;
    }
    std::ifstream ifs(reg_path, std::ios::binary);
    if (!ifs.is_open()) {
        out_corrupt = true;
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string raw = ss.str();
    size_t i = 0;
    fc::json::detail::skip_ws(raw, i);
    if (i >= raw.size() || raw[i++] != '[') {
        out_corrupt = true;
        return false;
    }
    fc::json::detail::skip_ws(raw, i);
    while (i < raw.size() && raw[i] != ']') {
        std::string item;
        if (!fc::json::detail::parse_string(raw, i, item)) {
            out_corrupt = true;
            return false;
        }
        if (!item.empty()) {
            out_dirs.push_back(fs::path(utf8_to_wide(item)));
        }
        fc::json::detail::skip_ws(raw, i);
        if (i < raw.size() && raw[i] == ',') {
            ++i;
            fc::json::detail::skip_ws(raw, i);
        } else {
            break;
        }
    }
    if (i >= raw.size() || raw[i++] != ']') {
        out_corrupt = true;
        return false;
    }
    fc::json::detail::skip_ws(raw, i);
    if (i != raw.size()) {
        out_corrupt = true;
        return false;
    }
    return true;
}

void register_store_consumer_locked(const fs::path& shared_assets_root, const fs::path& consumer_mods_dir) {
    if (consumer_mods_dir.empty() || has_reparse_point(consumer_mods_dir)) return;
    std::vector<fs::path> existing;
    bool corrupt = false;
    if (!read_store_consumers(shared_assets_root, existing, corrupt) || corrupt) {
        return; // Never overwrite a corrupt consumer registry silently.
    }
    std::map<std::string, std::string> by_key;
    auto add_entry = [&](const fs::path& p) {
        const std::string key = fc::normalize_path_key(p);
        if (key.empty()) return;
        std::error_code ec;
        fs::path norm = fs::weakly_canonical(p, ec);
        if (ec) norm = fs::absolute(p, ec);
        const std::wstring w = norm.wstring();
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                          nullptr, 0, nullptr, nullptr);
        if (n <= 0) return;
        std::string u8(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), u8.data(), n, nullptr, nullptr);
        by_key[key] = std::move(u8);
    };
    for (const auto& p : existing) add_entry(p);
    add_entry(consumer_mods_dir);

    std::ostringstream os;
    os << "[";
    bool first = true;
    for (const auto& kv : by_key) {
        if (!first) os << ",";
        first = false;
        os << fc::json::quote(kv.second);
    }
    os << "]\n";
    write_small_file_atomic(shared_assets_root / L".store_consumers.json", os.str());
}

bool hash_file_streaming(const fs::path& file_path,
                         uint64_t&       out_size,
                         std::string&    out_sha256_hex,
                         uint64_t&       out_bytes_read) {
    out_size = 0;
    out_sha256_hex.clear();
    out_bytes_read = 0;
    if (has_reparse_point(file_path)) return false;

    WinHandle h(CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!h.valid()) return false;

    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h.get(), &fsz) || fsz.QuadPart < 0) return false;
    const uint64_t total = static_cast<uint64_t>(fsz.QuadPart);

    StreamSha256 hasher;
    if (!hasher.init()) return false;

    std::vector<uint8_t> buf(kStreamChunkBytes);
    uint64_t rem = total;
    while (rem > 0) {
        const DWORD to_read = static_cast<DWORD>((std::min)(rem, static_cast<uint64_t>(buf.size())));
        DWORD got = 0;
        if (!ReadFile(h.get(), buf.data(), to_read, &got, nullptr) || got == 0) return false;
        if (!hasher.update(buf.data(), got)) return false;
        rem -= got;
        out_bytes_read += got;
    }

    uint8_t digest[32]{};
    if (!hasher.finish(digest, out_sha256_hex)) return false;
    out_size = total;
    return true;
}

/* ---- Strict ZIP/ZIP64 Store Reader (supports > 2 GiB / > 4 GiB payloads) ---- */
struct ZipEntryInfo {
    std::string name;
    uint16_t    method = 0;
    uint16_t    flags = 0;
    uint32_t    crc32 = 0;
    uint64_t    compressed_size = 0;
    uint64_t    uncompressed_size = 0;
    uint64_t    local_header_offset = 0;
    uint64_t    data_offset = 0;
};

bool parse_zip64_store_entries(HANDLE h, uint64_t file_size, std::vector<ZipEntryInfo>& out_entries, std::string& err) {
    out_entries.clear();
    if (file_size < 22) {
        err = "archive too small to be a valid .fcasset ZIP";
        return false;
    }

    const uint64_t tail_len = (std::min)(file_size, static_cast<uint64_t>(65557u));
    const uint64_t tail_off = file_size - tail_len;
    std::vector<uint8_t> tail(static_cast<size_t>(tail_len));
    if (!seek_abs(h, tail_off) || !read_exact_win(h, tail.data(), tail.size())) {
        err = "failed reading archive tail";
        return false;
    }

    int64_t eocd_rel = -1;
    for (int64_t i = static_cast<int64_t>(tail.size()) - 22; i >= 0; --i) {
        if (read_le32(tail.data() + i) == 0x06054B50u) {
            const uint16_t comment_len = read_le16(tail.data() + i + 20);
            if (static_cast<uint64_t>(i) + 22u + comment_len == tail.size()) {
                eocd_rel = i;
                break;
            }
        }
    }
    if (eocd_rel < 0) {
        err = "EOCD record not found in .fcasset archive";
        return false;
    }

    const uint64_t eocd_abs = tail_off + static_cast<uint64_t>(eocd_rel);
    uint64_t cd_entries = read_le16(tail.data() + eocd_rel + 10);
    uint64_t cd_size    = read_le32(tail.data() + eocd_rel + 12);
    uint64_t cd_offset  = read_le32(tail.data() + eocd_rel + 16);

    /* Check for ZIP64 EOCD Locator immediately preceding EOCD (20 bytes) */
    if (eocd_abs >= 20) {
        uint8_t loc[20]{};
        if (seek_abs(h, eocd_abs - 20) && read_exact_win(h, loc, sizeof(loc)) &&
            read_le32(loc) == 0x07064B50u) {
            const uint64_t z64_eocd_off = read_le64(loc + 8);
            if (z64_eocd_off + 56 > file_size) {
                err = "invalid ZIP64 EOCD offset";
                return false;
            }
            uint8_t z64[56]{};
            if (!seek_abs(h, z64_eocd_off) || !read_exact_win(h, z64, sizeof(z64)) ||
                read_le32(z64) != 0x06064B50u) {
                err = "invalid ZIP64 EOCD record";
                return false;
            }
            cd_entries = read_le64(z64 + 32);
            cd_size    = read_le64(z64 + 40);
            cd_offset  = read_le64(z64 + 48);
        }
    }

    if (cd_entries == 0 || cd_entries > 16 || cd_size > 1024u * 1024u || cd_offset + cd_size > file_size) {
        err = "invalid .fcasset central directory bounds";
        return false;
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cd_size));
    if (!seek_abs(h, cd_offset) || !read_exact_win(h, cd.data(), cd.size())) {
        err = "failed reading central directory";
        return false;
    }

    size_t pos = 0;
    for (uint64_t idx = 0; idx < cd_entries; ++idx) {
        if (pos + 46 > cd.size() || read_le32(cd.data() + pos) != 0x02014B50u) {
            err = "malformed central directory header";
            return false;
        }
        ZipEntryInfo e{};
        e.flags  = read_le16(cd.data() + pos + 8);
        e.method = read_le16(cd.data() + pos + 10);
        e.crc32  = read_le32(cd.data() + pos + 16);
        uint32_t csize32 = read_le32(cd.data() + pos + 20);
        uint32_t usize32 = read_le32(cd.data() + pos + 24);
        const uint16_t name_len    = read_le16(cd.data() + pos + 28);
        const uint16_t extra_len   = read_le16(cd.data() + pos + 30);
        const uint16_t comment_len = read_le16(cd.data() + pos + 32);
        uint32_t lhoff32 = read_le32(cd.data() + pos + 42);

        if (pos + 46u + name_len + extra_len + comment_len > cd.size()) {
            err = "truncated central directory entry";
            return false;
        }
        e.name.assign(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        e.compressed_size = csize32;
        e.uncompressed_size = usize32;
        e.local_header_offset = lhoff32;

        /* Parse ZIP64 Extended Information Extra Field (0x0001) */
        const uint8_t* extra = cd.data() + pos + 46 + name_len;
        size_t epos = 0;
        while (epos + 4 <= extra_len) {
            const uint16_t tag = read_le16(extra + epos);
            const uint16_t dsz = read_le16(extra + epos + 2);
            epos += 4;
            if (epos + dsz > extra_len) break;
            if (tag == 0x0001u) {
                size_t zpos = 0;
                if (usize32 == 0xFFFFFFFFu && zpos + 8 <= dsz) {
                    e.uncompressed_size = read_le64(extra + epos + zpos);
                    zpos += 8;
                }
                if (csize32 == 0xFFFFFFFFu && zpos + 8 <= dsz) {
                    e.compressed_size = read_le64(extra + epos + zpos);
                    zpos += 8;
                }
                if (lhoff32 == 0xFFFFFFFFu && zpos + 8 <= dsz) {
                    e.local_header_offset = read_le64(extra + epos + zpos);
                    zpos += 8;
                }
            }
            epos += dsz;
        }

        if ((e.flags & 0x1u) != 0) {
            err = "encrypted .fcasset entries are not allowed";
            return false;
        }
        if (e.method != 0u) {
            err = ".fcasset requires uncompressed Store (method=0) entries";
            return false;
        }
        if (e.compressed_size != e.uncompressed_size) {
            err = ".fcasset Store entry size mismatch";
            return false;
        }
        if (e.name.empty() || e.name.find('/') != std::string::npos ||
            e.name.find('\\') != std::string::npos || e.name.find("..") != std::string::npos) {
            err = "invalid or nested entry path in .fcasset";
            return false;
        }

        /* Inspect local file header to resolve exact data_offset */
        if (e.local_header_offset + 30 > file_size) {
            err = "invalid local file header offset";
            return false;
        }
        uint8_t lfh[30]{};
        if (!seek_abs(h, e.local_header_offset) || !read_exact_win(h, lfh, sizeof(lfh)) ||
            read_le32(lfh) != 0x04034B50u) {
            err = "malformed local file header";
            return false;
        }
        const uint16_t l_name_len  = read_le16(lfh + 26);
        const uint16_t l_extra_len = read_le16(lfh + 28);
        e.data_offset = e.local_header_offset + 30u + l_name_len + l_extra_len;
        if (e.data_offset + e.compressed_size > file_size) {
            err = "entry payload extends past end of archive";
            return false;
        }

        out_entries.push_back(std::move(e));
        pos += 46u + name_len + extra_len + comment_len;
    }

    return true;
}

uint64_t compute_dir_size(const fs::path& dir) {
    uint64_t total = 0;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) {
            total += static_cast<uint64_t>(entry.file_size(ec));
        }
    }
    return total;
}

} // namespace

bool is_valid_asset_token(std::string_view token) {
    return fc::state::is_valid_token(token);
}

bool is_valid_sha256_hex(std::string_view hex) {
    if (hex.size() != 64) return false;
    for (char c : hex) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

bool is_valid_semver(std::string_view ver) {
    const std::string t = trim_ascii(ver);
    if (t.empty() || t.size() > 32 || t.back() == '.') return false;
    int parts = 0;
    size_t pos = 0;
    while (pos < t.size()) {
        const size_t dot = t.find('.', pos);
        const std::string_view seg = (dot == std::string::npos) ? std::string_view(t).substr(pos)
                                                                 : std::string_view(t).substr(pos, dot - pos);
        if (seg.empty() || seg.size() > 6) return false;
        for (char c : seg) {
            if (c < '0' || c > '9') return false;
        }
        ++parts;
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return parts == 3;
}

bool is_valid_required_scope(std::string_view scope) {
    const std::string s = to_lower_ascii(trim_ascii(scope));
    return s == "both" || s == "server_only" || s == "client_only" || s == "optional";
}

bool is_valid_sync_policy(std::string_view policy) {
    const std::string p = to_lower_ascii(trim_ascii(policy));
    return p == "shared" || p == "host_only" || p == "local_only";
}

std::string compute_bundle_sha256(const std::vector<ExternalAssetFileEntry>& files) {
    if (files.empty()) return {};
    std::vector<ExternalAssetFileEntry> sorted = files;
    for (auto& f : sorted) {
        f.sha256 = to_lower_ascii(trim_ascii(f.sha256));
        if (!is_valid_asset_token(f.file) || f.size == 0 || !is_valid_sha256_hex(f.sha256)) return {};
    }
    std::sort(sorted.begin(), sorted.end(), [](const ExternalAssetFileEntry& a, const ExternalAssetFileEntry& b) {
        return a.file < b.file;
    });
    std::ostringstream os;
    os << "fcasset-bundle-v1\n";
    for (const auto& f : sorted) {
        os << f.file << '|' << f.size << '|' << f.sha256 << '\n';
    }
    const std::string payload = os.str();
    uint8_t digest[32]{};
    std::string hex;
    if (!fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), digest, hex)) {
        return {};
    }
    return hex;
}

AssetStoreReadLease::~AssetStoreReadLease() {
    release();
}

AssetStoreReadLease::AssetStoreReadLease(AssetStoreReadLease&& other) noexcept
    : active_(other.active_),
      lock_handle_(other.lock_handle_),
      pinned_handles_(std::move(other.pinned_handles_)) {
    other.active_ = false;
    other.lock_handle_ = nullptr;
    other.pinned_handles_.clear();
}

AssetStoreReadLease& AssetStoreReadLease::operator=(AssetStoreReadLease&& other) noexcept {
    if (this != &other) {
        release();
        active_ = other.active_;
        lock_handle_ = other.lock_handle_;
        pinned_handles_ = std::move(other.pinned_handles_);
        other.active_ = false;
        other.lock_handle_ = nullptr;
        other.pinned_handles_.clear();
    }
    return *this;
}

bool AssetStoreReadLease::acquire(const fs::path& shared_assets_root, std::string& out_error) {
    release();
    out_error.clear();
    std::error_code ec;
    if (shared_assets_root.empty() || has_reparse_point(shared_assets_root) ||
        !fs::is_directory(shared_assets_root, ec)) {
        out_error = "shared_assets store is missing, linked or invalid";
        return false;
    }

    // Check cross-install maintenance mutex without creating any file in shared_assets_root.
    const std::string store_key = compute_store_identity_key(shared_assets_root);
    const std::wstring mtx_name = L"Local\\FC_AssetStoreMaint_" + utf8_to_wide(store_key);
    HANDLE hMtx = OpenMutexW(SYNCHRONIZE, FALSE, mtx_name.c_str());
    if (hMtx) {
        const DWORD wr = WaitForSingleObject(hMtx, 0);
        if (wr == WAIT_TIMEOUT) {
            CloseHandle(hMtx);
            out_error = "External asset store maintenance in progress";
            return false;
        }
        if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
            ReleaseMutex(hMtx);
        }
        CloseHandle(hMtx);
    }

    // Open existing .maintenance.lock read-only (NEVER create it during runtime so read-only stores work!).
    const fs::path lock_path = shared_assets_root / L".maintenance.lock";
    if (has_reparse_point(lock_path)) {
        out_error = "External asset store maintenance lock is a reparse point";
        return false;
    }
    HANDLE h = CreateFileW(lock_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            // Read-only / manually populated store without .maintenance.lock; active assets will be pinned directly.
            active_ = true;
            return true;
        }
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
            out_error = "External asset store busy";
            return false;
        }
        out_error = "Cannot acquire shared asset read lease (err=" + std::to_string(err) + ")";
        return false;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
        info.nNumberOfLinks != 1) {
        CloseHandle(h);
        out_error = "External asset store maintenance lock is invalid";
        return false;
    }
    lock_handle_ = h;
    active_ = true;
    return true;
}

bool AssetStoreReadLease::pin_asset_files(const fs::path& installed_dir,
                                          const fs::path& payload_path,
                                          std::string&    out_error) {
    return pin_asset_files(installed_dir, std::vector<fs::path>{payload_path}, out_error);
}

bool AssetStoreReadLease::pin_asset_files(const fs::path&              installed_dir,
                                          const std::vector<fs::path>& payload_paths,
                                          std::string&                 out_error) {
    out_error.clear();
    if (!active_) {
        out_error = "Asset store read lease is not active";
        return false;
    }
    const size_t initial_pinned = pinned_handles_.size();
    auto rollback = [&]() {
        while (pinned_handles_.size() > initial_pinned) {
            CloseHandle(static_cast<HANDLE>(pinned_handles_.back()));
            pinned_handles_.pop_back();
        }
    };
    auto pin_one = [&](const fs::path& p) -> bool {
        if (p.empty() || has_reparse_point(p)) {
            out_error = "Cannot pin missing or linked external asset file";
            return false;
        }
        // Share read ONLY (no write, no delete) so concurrent GC/repair cannot remove or overwrite active files.
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            out_error = "Cannot pin active external asset file (err=" + std::to_string(GetLastError()) + ")";
            return false;
        }
        pinned_handles_.push_back(h);
        return true;
    };
    if (!pin_one(installed_dir / L"asset.json")) {
        rollback();
        return false;
    }
    for (const auto& pp : payload_paths) {
        if (!pin_one(pp)) {
            rollback();
            return false;
        }
    }
    return true;
}

void AssetStoreReadLease::release() noexcept {
    for (void* h : pinned_handles_) {
        if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(static_cast<HANDLE>(h));
        }
    }
    pinned_handles_.clear();
    if (lock_handle_ && lock_handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(lock_handle_));
        lock_handle_ = nullptr;
    }
    active_ = false;
}

bool default_shared_assets_root(fs::path& out_root, std::string& out_error) {
    fs::path root;
    out_root.clear();
    if (!fc::resolve_install_root(root, out_error)) {
        return false;
    }
    out_root = default_shared_assets_root_for(root);
    return true;
}

fs::path default_shared_assets_root_for(const fs::path& install_root) {
    return install_root / L"shared_assets";
}

bool legacy_localappdata_shared_assets_root(fs::path& out_root, std::string& out_error) {
    out_root.clear();
    PWSTR known = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &known);
    if (FAILED(hr) || !known || !*known) {
        if (known) CoTaskMemFree(known);
        out_error = "failed to resolve FOLDERID_LocalAppData";
        return false;
    }
    fs::path base(known);
    CoTaskMemFree(known);
    out_root = base / L"FrostCompose" / L"shared_assets";
    return true;
}

std::string compute_store_identity_key(const fs::path& shared_assets_root) {
    const std::string key = fc::normalize_path_key(shared_assets_root);
    uint8_t digest[32]{};
    std::string hex;
    if (!fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(key.data()), key.size(), digest, hex)) {
        return {};
    }
    return hex.substr(0, 32);
}

fs::path resolve_verification_record_path(const fs::path& verification_cache_root,
                                          const fs::path& shared_assets_root,
                                          std::string_view asset_id,
                                          std::string_view sha256) {
    const std::string store_key = compute_store_identity_key(shared_assets_root);
    const std::string id_norm = to_lower_ascii(trim_ascii(asset_id));
    const std::string sha_norm = to_lower_ascii(trim_ascii(sha256));
    if (verification_cache_root.empty() || store_key.empty() ||
        !is_valid_asset_token(id_norm) || !is_valid_sha256_hex(sha_norm)) {
        return {};
    }
    return verification_cache_root / utf8_to_wide(store_key) / utf8_to_wide(id_norm) /
           utf8_to_wide(sha_norm + ".json");
}

ImportAssetResult import_fcasset_archive(const fs::path&           archive_path,
                                         const fs::path&           shared_assets_root,
                                         const ImportAssetOptions& opts) {
    ImportAssetResult res{};
    if (shared_assets_root.empty() || has_reparse_point(shared_assets_root)) {
        res.error = "invalid shared_assets root directory";
        return res;
    }
    if (has_reparse_point(archive_path)) {
        res.error = "refusing to import .fcasset through reparse point";
        return res;
    }

    WinHandle hArc(CreateFileW(archive_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!hArc.valid()) {
        res.error = "failed to open .fcasset archive";
        return res;
    }
    LARGE_INTEGER arc_sz{};
    if (!GetFileSizeEx(hArc.get(), &arc_sz) || arc_sz.QuadPart <= 0) {
        res.error = "failed to query .fcasset archive size";
        return res;
    }

    std::vector<ZipEntryInfo> entries;
    if (!parse_zip64_store_entries(hArc.get(), static_cast<uint64_t>(arc_sz.QuadPart), entries, res.error)) {
        return res;
    }
    if (entries.size() < 2u || entries.size() > 16u) {
        res.error = ".fcasset archive must contain fcasset.json and 1..15 declared payload files";
        return res;
    }

    const ZipEntryInfo* manifest_entry = nullptr;
    for (const auto& e : entries) {
        if (to_lower_ascii(e.name) == "fcasset.json") {
            if (manifest_entry) {
                res.error = "duplicate fcasset.json in archive";
                return res;
            }
            manifest_entry = &e;
        }
    }
    if (!manifest_entry || manifest_entry->uncompressed_size == 0 ||
        manifest_entry->uncompressed_size > kMaxManifestBytes) {
        res.error = "missing or oversized fcasset.json in archive";
        return res;
    }

    std::string manifest_raw(static_cast<size_t>(manifest_entry->uncompressed_size), '\0');
    if (!seek_abs(hArc.get(), manifest_entry->data_offset) ||
        !read_exact_win(hArc.get(), manifest_raw.data(), manifest_raw.size())) {
        res.error = "failed reading fcasset.json from archive";
        return res;
    }

    ExternalAssetManifest manifest{};
    if (!parse_asset_manifest_json(manifest_raw, manifest, res.error)) {
        return res;
    }

    if (!opts.expected_asset_id.empty() &&
        to_lower_ascii(trim_ascii(opts.expected_asset_id)) != manifest.asset_id) {
        res.error = "fcasset asset_id does not match expected declaration";
        return res;
    }
    if (!opts.expected_sha256.empty() &&
        to_lower_ascii(trim_ascii(opts.expected_sha256)) != manifest.sha256) {
        res.error = "fcasset sha256 does not match expected declaration";
        return res;
    }
    if (opts.expected_size > 0 && opts.expected_size != manifest.size) {
        res.error = "fcasset size does not match expected declaration";
        return res;
    }
    if (!opts.expected_host_build.empty() &&
        trim_ascii(opts.expected_host_build) != manifest.target_host_build) {
        res.error = "fcasset target_host_build does not match expected host build";
        return res;
    }

    const auto declared_files = effective_manifest_files(manifest);
    if (entries.size() != 1u + declared_files.size()) {
        res.error = ".fcasset archive entry count does not match declared files";
        return res;
    }
    std::vector<const ZipEntryInfo*> payload_entries;
    payload_entries.reserve(declared_files.size());
    for (const auto& df : declared_files) {
        const ZipEntryInfo* matched = nullptr;
        for (const auto& e : entries) {
            if (&e == manifest_entry) continue;
            if (e.name == df.file) {
                matched = &e;
                break;
            }
        }
        if (!matched) {
            res.error = "declared payload file not found in .fcasset archive: " + df.file;
            return res;
        }
        if (matched->uncompressed_size != df.size) {
            res.error = "archive payload size disagrees with fcasset.json size for " + df.file;
            return res;
        }
        payload_entries.push_back(matched);
    }

    std::error_code ec;
    StoreMaintenanceLock maintenance;
    if (!maintenance.acquire(shared_assets_root, res.error) ||
        has_reparse_point(shared_assets_root / L".staging")) {
        if (res.error.empty()) res.error = "External asset store busy, linked or unavailable";
        return res;
    }
    fs::create_directories(shared_assets_root / L".staging", ec);
    if (ec) {
        res.error = "failed to create shared_assets staging directory";
        return res;
    }

    const fs::path cache_root = resolve_effective_cache_root(opts.verification_cache_root);
    const fs::path asset_parent = shared_assets_root / utf8_to_wide(manifest.asset_id);
    const fs::path final_dir = asset_parent / utf8_to_wide(manifest.sha256);

    if (has_reparse_point(asset_parent) || has_reparse_point(final_dir)) {
        res.error = "Invalid linked asset destination";
        return res;
    }
    bool repair = false;
    if (fs::exists(final_dir, ec)) {
        VerifyAssetOptions vopts{};
        vopts.expected_size = manifest.size;
        vopts.expected_host_build = manifest.target_host_build;
        vopts.force_rehash = false;
        vopts.verification_cache_root = cache_root;
        const auto existing = verify_installed_asset(shared_assets_root, manifest.asset_id,
                                                     manifest.sha256, vopts);
        if (existing.status == AssetVerifyStatus::Ok) {
            if (!opts.consumer_mods_dir.empty()) {
                register_store_consumer_locked(shared_assets_root, opts.consumer_mods_dir);
            }
            res.ok = true;
            res.already_installed = true;
            res.payload_bytes_read = existing.payload_bytes_read;
            res.installed_dir = final_dir;
            res.payload_path = existing.payload_path;
            res.manifest = manifest;
            return res;
        }
        if (existing.status == AssetVerifyStatus::IoError) { res.error = existing.error; return res; }
        repair = true;
    }

    static std::atomic<uint64_t> s_stage_seq{1};
    const std::wstring stage_name = L"import_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                    std::to_wstring(GetCurrentThreadId()) + L"_" +
                                    std::to_wstring(s_stage_seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path stage_dir = shared_assets_root / L".staging" / stage_name;
    if (!fs::create_directory(stage_dir, ec)) {
        res.error = "failed creating staging folder";
        return res;
    }

    auto cleanup_stage = [&]() {
        std::error_code cec;
        fs::remove_all(stage_dir, cec);
    };

    std::vector<uint8_t> buf(kStreamChunkBytes);
    for (size_t fi = 0; fi < declared_files.size(); ++fi) {
        const auto& df = declared_files[fi];
        const ZipEntryInfo* pe = payload_entries[fi];
        const fs::path staged_payload = stage_dir / utf8_to_wide(df.file);
        WinHandle hOut(CreateFileW(staged_payload.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!hOut.valid()) {
            cleanup_stage();
            res.error = "failed creating staged payload file: " + df.file;
            return res;
        }

        StreamSha256 hasher;
        if (!hasher.init() || !seek_abs(hArc.get(), pe->data_offset)) {
            hOut.reset();
            cleanup_stage();
            res.error = "failed initializing streaming payload verifier";
            return res;
        }

        uint64_t remaining = df.size;
        while (remaining > 0) {
            const DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<uint64_t>(buf.size())));
            if (!read_exact_win(hArc.get(), buf.data(), chunk)) {
                hOut.reset();
                cleanup_stage();
                res.error = "streaming read failed during .fcasset import";
                return res;
            }
            res.payload_bytes_read += chunk;
            if (opts.abort_after_bytes > 0 && res.payload_bytes_read >= opts.abort_after_bytes) {
                /* Simulated slow-disk / power-loss interruption: leave staging dir behind for recovery test */
                hOut.reset();
                res.error = "import interrupted before completion";
                return res;
            }
            if (!hasher.update(buf.data(), chunk) || !write_exact_win(hOut.get(), buf.data(), chunk)) {
                hOut.reset();
                cleanup_stage();
                res.error = "streaming write/hash failed during .fcasset import";
                return res;
            }
            remaining -= chunk;
        }

        if (!FlushFileBuffers(hOut.get())) {
            hOut.reset();
            cleanup_stage();
            res.error = "failed flushing staged payload";
            return res;
        }
        hOut.reset();

        uint8_t digest[32]{};
        std::string actual_hex;
        if (!hasher.finish(digest, actual_hex)) {
            cleanup_stage();
            res.error = "SHA-256 finalization failed";
            return res;
        }
        if (actual_hex != df.sha256) {
            cleanup_stage();
            res.error = "payload SHA-256 mismatch for " + df.file + " (expected " + df.sha256 + ", actual " + actual_hex + ")";
            return res;
        }
    }

    if (!write_small_file_atomic(stage_dir / L"asset.json", serialize_asset_manifest_json(manifest))) {
        cleanup_stage();
        res.error = "failed writing staged asset.json";
        return res;
    }

    fs::create_directories(asset_parent, ec);
    if (ec) {
        cleanup_stage();
        res.error = "failed creating shared_assets/<asset_id> parent directory";
        return res;
    }

    const auto backup = stage_dir.wstring() + L".previous";
    if (repair && !MoveFileExW(final_dir.c_str(), backup.c_str(), MOVEFILE_WRITE_THROUGH)) {
        cleanup_stage();
        res.error = "Cannot stage previous asset version";
        return res;
    }
    if (!MoveFileExW(stage_dir.c_str(), final_dir.c_str(), MOVEFILE_WRITE_THROUGH)) {
        res.error = "Failed atomic publish of external asset directory";
        if (repair && !MoveFileExW(backup.c_str(), final_dir.c_str(), MOVEFILE_WRITE_THROUGH))
            res.error += "; previous version retained in .staging";
        cleanup_stage();
        return res;
    }
    if (repair) fs::remove_all(backup, ec);
    if (!opts.consumer_mods_dir.empty()) {
        register_store_consumer_locked(shared_assets_root, opts.consumer_mods_dir);
    }
    // Verification record is stored out-of-tree under mods-data/@fc/asset-verification/;
    // failure never invalidates the import and simply requires full verification on next use.
    write_trust_record_out_of_tree(cache_root, shared_assets_root, final_dir, manifest);

    res.ok = true;
    res.installed_dir = final_dir;
    res.payload_path = final_dir / utf8_to_wide(manifest.payload_file);
    res.manifest = manifest;
    return res;
}

VerifyAssetResult verify_installed_asset(const fs::path&           shared_assets_root,
                                         std::string_view          asset_id,
                                         std::string_view          expected_sha256,
                                         const VerifyAssetOptions& opts) {
    VerifyAssetResult res{};
    const std::string id_norm = to_lower_ascii(trim_ascii(asset_id));
    const std::string sha_norm = to_lower_ascii(trim_ascii(expected_sha256));
    if (!is_valid_asset_token(id_norm) || !is_valid_sha256_hex(sha_norm)) {
        res.status = AssetVerifyStatus::InvalidMetadata;
        res.error = "invalid asset_id or sha256";
        return res;
    }
    if (shared_assets_root.empty() || has_reparse_point(shared_assets_root)) {
        res.status = AssetVerifyStatus::IoError;
        res.error = "invalid shared_assets root";
        return res;
    }

    const fs::path id_dir = shared_assets_root / utf8_to_wide(id_norm);
    const fs::path ver_dir = id_dir / utf8_to_wide(sha_norm);
    std::error_code ec;
    if (!fs::exists(ver_dir, ec) || !fs::is_directory(ver_dir, ec)) {
        res.status = AssetVerifyStatus::Missing;
        res.error = "external asset not installed: " + id_norm + "@" + sha_norm.substr(0, 12);
        return res;
    }
    if (has_reparse_point(id_dir) || has_reparse_point(ver_dir)) {
        res.status = AssetVerifyStatus::IntegrityFailed;
        res.tampered = true;
        res.error = "reparse point detected inside shared_assets tree";
        return res;
    }

    const fs::path manifest_path = ver_dir / L"asset.json";
    if (has_reparse_point(manifest_path) || !fs::is_regular_file(manifest_path, ec)) {
        res.status = AssetVerifyStatus::InvalidMetadata;
        res.error = "missing asset.json in installed external asset";
        return res;
    }

    std::ifstream mfs(manifest_path, std::ios::binary);
    std::ostringstream mss;
    mss << mfs.rdbuf();
    ExternalAssetManifest manifest{};
    if (!parse_asset_manifest_json(mss.str(), manifest, res.error)) {
        res.status = AssetVerifyStatus::InvalidMetadata;
        return res;
    }
    if (manifest.asset_id != id_norm || manifest.sha256 != sha_norm) {
        res.status = AssetVerifyStatus::IntegrityFailed;
        res.tampered = true;
        res.error = "asset.json identity does not match content-addressed directory";
        return res;
    }
    if (opts.expected_size > 0 && manifest.size != opts.expected_size) {
        res.status = AssetVerifyStatus::IntegrityFailed;
        res.tampered = true;
        res.error = "installed asset size does not match declaration";
        return res;
    }
    if (!opts.expected_host_build.empty() && manifest.target_host_build != trim_ascii(opts.expected_host_build)) {
        res.status = AssetVerifyStatus::InvalidMetadata;
        res.error = "installed asset target_host_build mismatch";
        return res;
    }

    const auto declared_files = effective_manifest_files(manifest);
    std::vector<fs::path> file_paths;
    file_paths.reserve(declared_files.size());
    for (const auto& df : declared_files) {
        const fs::path fp = ver_dir / utf8_to_wide(df.file);
        if (has_reparse_point(fp) || !fs::is_regular_file(fp, ec)) {
            res.status = AssetVerifyStatus::Missing;
            res.error = "payload file missing inside installed external asset: " + df.file;
            return res;
        }
        file_paths.push_back(fp);
    }
    const fs::path payload_path = ver_dir / utf8_to_wide(manifest.payload_file);

    // Pin before trusting identity or streaming bytes. Verify the metadata still describes the pinned set.
    if (opts.lease) {
        if (!opts.lease->pin_asset_files(ver_dir, file_paths, res.error)) {
            res.status = AssetVerifyStatus::IoError;
            return res;
        }
        std::ifstream pinned(manifest_path, std::ios::binary);
        if (!pinned || std::string(std::istreambuf_iterator<char>(pinned), {}) != mss.str()) {
            res.status = AssetVerifyStatus::IntegrityFailed;
            res.error = "Asset manifest changed during verification";
            return res;
        }
    }
    res.installed_dir = ver_dir;
    res.payload_path = payload_path;
    res.manifest = manifest;

    const fs::path cache_root = resolve_effective_cache_root(opts.verification_cache_root);
    const std::string store_key = compute_store_identity_key(shared_assets_root);
    const fs::path trust_path = resolve_verification_record_path(cache_root, shared_assets_root, id_norm, sha_norm);

    /* Fast path: reuse verified out-of-tree trust record ONLY when store_key + FileId + Size + LastWriteTime + NTFS USN all match. */
    if (!opts.force_rehash && !opts.disable_usn_fast_path && !trust_path.empty()) {
        TrustRecord tr{};
        if (read_trust_record(trust_path, tr) &&
            tr.store_key == store_key &&
            tr.asset_id == manifest.asset_id &&
            tr.version == manifest.version &&
            tr.target_host_build == manifest.target_host_build &&
            tr.payload_file == manifest.payload_file &&
            tr.size == manifest.size &&
            tr.sha256 == manifest.sha256) {
            if (manifest.files.empty() && tr.schema_version == 2) {
                const FileIdentitySnapshot cur = capture_file_identity(payload_path);
                if (cur.ok && cur.usn_available && tr.usn_available &&
                    tr.volume_serial == cur.volume_serial &&
                    tr.file_id_hex == cur.file_id_hex &&
                    tr.size == cur.file_size &&
                    tr.last_write_ft == cur.last_write_ft &&
                    tr.usn == cur.usn) {
                    res.status = AssetVerifyStatus::Ok;
                    res.reused_trust_record = true;
                    res.payload_bytes_read = 0;
                    return res;
                }
            } else if (!manifest.files.empty() && tr.schema_version == 3 && tr.files.size() == manifest.files.size()) {
                bool all_match = true;
                for (size_t i = 0; i < manifest.files.size(); ++i) {
                    const auto& df = manifest.files[i];
                    const TrustFileRecord* match = nullptr;
                    for (const auto& tf : tr.files) {
                        if (tf.file == df.file) { match = &tf; break; }
                    }
                    const FileIdentitySnapshot cur = capture_file_identity(file_paths[i]);
                    if (!match || !cur.ok || !cur.usn_available || !match->usn_available ||
                        match->size != df.size || match->sha256 != df.sha256 ||
                        match->volume_serial != cur.volume_serial ||
                        match->file_id_hex != cur.file_id_hex ||
                        match->size != cur.file_size ||
                        match->last_write_ft != cur.last_write_ft ||
                        match->usn != cur.usn) {
                        all_match = false;
                        break;
                    }
                }
                if (all_match) {
                    res.status = AssetVerifyStatus::Ok;
                    res.reused_trust_record = true;
                    res.payload_bytes_read = 0;
                    return res;
                }
            }
        }
    }

    /* Trust record missing, untrusted, non-USN volume, moved store, or file identity/USN changed -> full streaming rehash. */
    uint64_t total_bytes_read = 0;
    for (size_t i = 0; i < declared_files.size(); ++i) {
        const auto& df = declared_files[i];
        uint64_t actual_size = 0;
        std::string actual_sha;
        uint64_t bytes_read = 0;
        if (!hash_file_streaming(file_paths[i], actual_size, actual_sha, bytes_read)) {
            res.status = AssetVerifyStatus::IoError;
            res.error = "failed streaming re-verification of external asset payload: " + df.file;
            return res;
        }
        total_bytes_read += bytes_read;
        if (actual_size != df.size || actual_sha != df.sha256) {
            res.rehashed = true;
            res.payload_bytes_read = total_bytes_read;
            res.status = AssetVerifyStatus::IntegrityFailed;
            res.tampered = true;
            res.error = "external asset payload tampered or corrupted (sha256 mismatch): " + df.file;
            return res;
        }
    }
    res.rehashed = true;
    res.payload_bytes_read = total_bytes_read;

    /* Rehash succeeded; refresh out-of-tree trust record if cache is writable. Never fails verification if unwritable. */
    if (!opts.disable_usn_fast_path) {
        res.trust_cache_written = write_trust_record_out_of_tree(cache_root, shared_assets_root, ver_dir, manifest);
    }
    res.status = AssetVerifyStatus::Ok;
    return res;
}

VerifyAssetResult verify_installed_asset(const fs::path&  shared_assets_root,
                                         std::string_view asset_id,
                                         std::string_view expected_sha256,
                                         uint64_t         expected_size,
                                         std::string_view expected_host_build,
                                         bool             force_rehash,
                                         const fs::path&  verification_cache_root) {
    VerifyAssetOptions opts{};
    opts.expected_size = expected_size;
    opts.expected_host_build = std::string(expected_host_build);
    opts.force_rehash = force_rehash;
    opts.verification_cache_root = verification_cache_root;
    return verify_installed_asset(shared_assets_root, asset_id, expected_sha256, opts);
}

std::vector<InstalledAssetSummary> list_installed_assets(const fs::path& shared_assets_root,
                                                         const fs::path& verification_cache_root) {
    std::vector<InstalledAssetSummary> out;
    std::error_code ec;
    if (!fs::exists(shared_assets_root, ec) || !fs::is_directory(shared_assets_root, ec)) {
        return out;
    }
    const fs::path cache_root = resolve_effective_cache_root(verification_cache_root);
    for (const auto& id_ent : fs::directory_iterator(shared_assets_root, ec)) {
        if (ec || !id_ent.is_directory(ec)) continue;
        const std::wstring id_name = id_ent.path().filename().wstring();
        if (id_name.empty() || id_name[0] == L'.') continue;
        for (const auto& ver_ent : fs::directory_iterator(id_ent.path(), ec)) {
            if (ec || !ver_ent.is_directory(ec)) continue;
            const fs::path mp = ver_ent.path() / L"asset.json";
            if (!fs::is_regular_file(mp, ec)) continue;
            std::ifstream ifs(mp, std::ios::binary);
            std::ostringstream ss;
            ss << ifs.rdbuf();
            ExternalAssetManifest m{};
            std::string err;
            if (!parse_asset_manifest_json(ss.str(), m, err)) continue;
            InstalledAssetSummary s{};
            s.manifest = m;
            s.installed_dir = ver_ent.path();
            s.payload_path = ver_ent.path() / utf8_to_wide(m.payload_file);
            const fs::path trust_path = resolve_verification_record_path(cache_root, shared_assets_root, m.asset_id, m.sha256);
            s.trust_record_present = !trust_path.empty() && fs::is_regular_file(trust_path, ec);
            out.push_back(std::move(s));
        }
    }
    std::sort(out.begin(), out.end(), [](const InstalledAssetSummary& a, const InstalledAssetSummary& b) {
        if (a.manifest.asset_id != b.manifest.asset_id) return a.manifest.asset_id < b.manifest.asset_id;
        return a.manifest.sha256 < b.manifest.sha256;
    });
    return out;
}

bool collect_store_referenced_assets(const fs::path&                                shared_assets_root,
                                     const std::vector<fs::path>&                   mods_dirs,
                                     std::set<std::pair<std::string, std::string>>& out_referenced_pairs,
                                     std::vector<std::string>&                      out_unproven_consumers,
                                     std::string&                                   out_error) {
    out_referenced_pairs.clear();
    out_unproven_consumers.clear();
    out_error.clear();

    std::map<std::string, fs::path> all_dirs;
    for (const auto& d : mods_dirs) {
        if (d.empty()) continue;
        const std::string k = fc::normalize_path_key(d);
        if (!k.empty()) all_dirs[k] = d;
    }

    std::vector<fs::path> registered;
    bool reg_corrupt = false;
    if (!read_store_consumers(shared_assets_root, registered, reg_corrupt) || reg_corrupt) {
        out_unproven_consumers.push_back(".store_consumers.json (corrupt or unreadable)");
    } else {
        for (const auto& d : registered) {
            const std::string k = fc::normalize_path_key(d);
            if (!k.empty()) all_dirs[k] = d;
        }
    }

    if (all_dirs.empty()) {
        out_error = "No mods directory available to establish external asset references";
        return false;
    }

    std::error_code ec;
    for (const auto& [key, mods_dir] : all_dirs) {
        if (has_reparse_point(mods_dir) || !fs::exists(mods_dir, ec) || !fs::is_directory(mods_dir, ec)) {
            out_unproven_consumers.push_back(key + " (missing, linked, or inaccessible)");
            continue;
        }
        bool dir_ok = true;
        for (const auto& ent : fs::directory_iterator(mods_dir, ec)) {
            if (ec) {
                dir_ok = false;
                break;
            }
            if (!ent.is_directory(ec)) continue;
            if (has_reparse_point(ent.path())) {
                dir_ok = false;
                break;
            }
            const fs::path mp = ent.path() / L"mod.json";
            if (!fs::exists(mp, ec)) continue;
            if (has_reparse_point(mp) || !fs::is_regular_file(mp, ec)) {
                dir_ok = false;
                break;
            }
            std::ifstream ifs(mp, std::ios::binary);
            if (!ifs.is_open()) {
                dir_ok = false;
                break;
            }
            std::ostringstream ss;
            ss << ifs.rdbuf();
            fc::conflict::ModManifest m{};
            if (!fc::conflict::parse_mod_manifest_json(ss.str(), m) || !fc::audit::audit_mod_manifest(m).ok) {
                dir_ok = false;
                break;
            }
            for (const auto& ea : m.external_assets) {
                out_referenced_pairs.insert({to_lower_ascii(trim_ascii(ea.asset_id)),
                                             to_lower_ascii(trim_ascii(ea.sha256))});
            }
        }
        if (ec || !dir_ok) {
            out_unproven_consumers.push_back(key + " (invalid or unreadable mod manifest)");
        }
    }
    return true;
}

GcAssetsResult gc_unreferenced_assets(const fs::path&                                      shared_assets_root,
                                      const std::set<std::pair<std::string, std::string>>& referenced_pairs,
                                      bool                                                 dry_run,
                                      bool                                                 retain_all_due_to_unproven,
                                    const std::vector<fs::path>&                         consumers) {
    GcAssetsResult res{};
    std::error_code ec;
    if (!fs::exists(shared_assets_root, ec)) {
        res.ok = true;
        return res;
    }
    if (has_reparse_point(shared_assets_root) || !fs::is_directory(shared_assets_root, ec)) {
        res.error = "invalid shared_assets root";
        return res;
    }

    StoreMaintenanceLock maintenance;
    if (!maintenance.acquire(shared_assets_root, res.error)) {
        if (res.error.empty()) res.error = "External asset store busy";
        return res;
    }

    // Re-read under the maintenance lock. An import may have registered a new consumer since preview.
    std::set<std::pair<std::string, std::string>> refreshed;
    if (!consumers.empty()) {
        std::vector<std::string> unknown;
        if (!collect_store_referenced_assets(shared_assets_root, consumers, refreshed, unknown, res.error)) return res;
        retain_all_due_to_unproven |= !unknown.empty() || !fs::is_regular_file(shared_assets_root / L".store_consumers.json", ec);
    }
    // 1. Clean abandoned .staging subdirectories
    const fs::path staging_root = shared_assets_root / L".staging";
    if (fs::exists(staging_root, ec) && fs::is_directory(staging_root, ec) && !has_reparse_point(staging_root)) {
        for (const auto& ent : fs::directory_iterator(staging_root, ec)) {
            if (ec) { res.error = "Cannot enumerate staging"; return res; }
            if (has_reparse_point(ent.path()) || ent.path().extension() == L".previous") continue;
            const uint64_t bytes = ent.is_directory(ec) ? compute_dir_size(ent.path())
                                                        : static_cast<uint64_t>(ent.file_size(ec));
            res.removed_staging_dirs++;
            res.reclaimed_bytes += bytes;
            res.removed_entries.push_back(".staging/" + filename_utf8(ent.path()));
            if (!dry_run) {
                fs::remove_all(ent.path(), ec);
                if (ec) { res.error = ec.message(); return res; }
            }
        }
    }

    /* 2. Remove unreferenced <asset_id>/<sha256>/ versions (retain conservatively if unproven or active) */
    for (const auto& id_ent : fs::directory_iterator(shared_assets_root, ec)) {
        if (ec || !id_ent.is_directory(ec) || has_reparse_point(id_ent.path())) continue;
        const std::string id_str = to_lower_ascii(filename_utf8(id_ent.path()));
        if (id_str.empty() || id_str[0] == '.') continue;

        size_t kept = 0;
        for (const auto& ver_ent : fs::directory_iterator(id_ent.path(), ec)) {
            if (ec || !ver_ent.is_directory(ec) || has_reparse_point(ver_ent.path())) continue;
            const std::string sha_str = to_lower_ascii(filename_utf8(ver_ent.path()));
            if (!is_valid_asset_token(id_str) || !is_valid_sha256_hex(sha_str) || referenced_pairs.count({id_str, sha_str}) > 0 || refreshed.count({id_str, sha_str}) > 0) {
                ++kept;
                continue;
            }
            if (retain_all_due_to_unproven) {
                ++kept;
                res.retained_unproven_versions++;
                res.warnings.push_back("Retained " + id_str + "/" + sha_str + " because another consumer installation could not be verified");
                continue;
            }
            const uint64_t bytes = compute_dir_size(ver_ent.path());
            if (!dry_run) {
                fs::remove_all(ver_ent.path(), ec);
                if (ec) {
                    res.error = "Cannot remove asset version " + id_str + "/" + sha_str + " (may be in use): " + ec.message();
                    return res;
                }
            }
            res.removed_versions++;
            res.reclaimed_bytes += bytes;
            res.removed_entries.push_back(id_str + "/" + sha_str);
        }
        if (kept == 0 && !dry_run) {
            fs::remove(id_ent.path(), ec);
        }
    }

    res.ok = true;
    return res;
}

bool compute_shared_assets_snapshot_hash(const std::vector<ExternalAssetDeclaration>& declarations,
                                         bool&                                        out_has_shared,
                                         uint8_t                                      out_digest[32],
                                         std::string&                                 out_hex) {
    out_has_shared = false;
    out_hex.clear();
    std::memset(out_digest, 0, 32);

    std::vector<const ExternalAssetDeclaration*> shared;
    for (const auto& d : declarations) {
        if (to_lower_ascii(trim_ascii(d.sync_policy)) == "shared") {
            shared.push_back(&d);
        }
    }
    if (shared.empty()) return true;

    std::sort(shared.begin(), shared.end(), [](const ExternalAssetDeclaration* a, const ExternalAssetDeclaration* b) {
        const std::string ka = to_lower_ascii(trim_ascii(a->asset_id));
        const std::string kb = to_lower_ascii(trim_ascii(b->asset_id));
        if (ka != kb) return ka < kb;
        return to_lower_ascii(trim_ascii(a->sha256)) < to_lower_ascii(trim_ascii(b->sha256));
    });

    StreamSha256 hasher;
    if (!hasher.init()) return false;
    const uint8_t nul = 0;
    for (const auto* d : shared) {
        const std::string id_l = to_lower_ascii(trim_ascii(d->asset_id));
        const std::string ver_t = trim_ascii(d->version);
        const std::string sha_l = to_lower_ascii(trim_ascii(d->sha256));
        uint8_t raw_sha[32]{};
        if (!hex_to_bytes32(sha_l, raw_sha)) return false;

        uint8_t le_size[8]{};
        for (int b = 0; b < 8; ++b) le_size[b] = static_cast<uint8_t>((d->size >> (b * 8)) & 0xFFu);

        if (!hasher.update(id_l.data(), id_l.size()) ||
            !hasher.update(&nul, 1) ||
            !hasher.update(ver_t.data(), ver_t.size()) ||
            !hasher.update(&nul, 1) ||
            !hasher.update(le_size, 8) ||
            !hasher.update(raw_sha, 32)) {
            return false;
        }
    }
    if (!hasher.finish(out_digest, out_hex)) return false;
    out_has_shared = true;
    return true;
}

bool create_fcasset_archive(const fs::path&              payload_source_path,
                            const ExternalAssetManifest& manifest_in,
                            const fs::path&              out_archive_path,
                            std::string&                 out_error) {
    ExternalAssetManifest manifest = manifest_in;
    manifest.asset_id = to_lower_ascii(trim_ascii(manifest.asset_id));
    manifest.sha256 = to_lower_ascii(trim_ascii(manifest.sha256));

    WinHandle hIn(CreateFileW(payload_source_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!hIn.valid()) {
        out_error = "failed to open payload source";
        return false;
    }
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(hIn.get(), &fsz) || fsz.QuadPart <= 0) {
        out_error = "invalid payload source size";
        return false;
    }
    const uint64_t payload_size = static_cast<uint64_t>(fsz.QuadPart);

    /* First streaming pass to compute CRC32 + SHA256 if caller didn't supply SHA256 */
    StreamSha256 hasher;
    if (!hasher.init()) {
        out_error = "failed to init SHA256";
        return false;
    }
    uint32_t payload_crc = 0;
    std::vector<uint8_t> buf(kStreamChunkBytes);
    uint64_t rem = payload_size;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(rem, static_cast<uint64_t>(buf.size())));
        if (!read_exact_win(hIn.get(), buf.data(), chunk)) {
            out_error = "failed reading payload for hashing";
            return false;
        }
        payload_crc = crc32_update(payload_crc, buf.data(), chunk);
        if (!hasher.update(buf.data(), chunk)) {
            out_error = "failed hashing payload";
            return false;
        }
        rem -= chunk;
    }
    uint8_t digest[32]{};
    std::string computed_sha;
    if (!hasher.finish(digest, computed_sha)) {
        out_error = "failed finalizing payload hash";
        return false;
    }
    if (manifest.size == 0) manifest.size = payload_size;
    if (manifest.sha256.empty()) manifest.sha256 = computed_sha;

    const std::string manifest_json = serialize_asset_manifest_json(manifest);
    const uint32_t manifest_crc = crc32_update(0, reinterpret_cast<const uint8_t*>(manifest_json.data()),
                                               manifest_json.size());

    std::error_code ec;
    if (out_archive_path.has_parent_path()) {
        fs::create_directories(out_archive_path.parent_path(), ec);
    }
    WinHandle hOut(CreateFileW(out_archive_path.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!hOut.valid()) {
        out_error = "failed creating output .fcasset archive";
        return false;
    }

    uint64_t cur_offset = 0;
    struct WrittenEntry {
        std::string name;
        uint32_t    crc = 0;
        uint64_t    size = 0;
        uint64_t    lh_offset = 0;
        bool        use_zip64 = false;
    };
    std::vector<WrittenEntry> written;

    auto write_local_header = [&](const std::string& name, uint32_t crc, uint64_t size, WrittenEntry& we) -> bool {
        we.name = name;
        we.crc = crc;
        we.size = size;
        we.lh_offset = cur_offset;
        we.use_zip64 = (size >= 0xFFFFFFFFULL || cur_offset >= 0xFFFFFFFFULL);

        std::vector<uint8_t> extra;
        if (we.use_zip64) {
            write_le16(extra, 0x0001u);
            write_le16(extra, 16u);
            write_le64(extra, size);
            write_le64(extra, size);
        }

        std::vector<uint8_t> lfh;
        write_le32(lfh, 0x04034B50u);
        write_le16(lfh, we.use_zip64 ? 45u : 20u);
        write_le16(lfh, 0u);
        write_le16(lfh, 0u); /* Store */
        write_le16(lfh, 0u);
        write_le16(lfh, 0u);
        write_le32(lfh, crc);
        write_le32(lfh, we.use_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(size));
        write_le32(lfh, we.use_zip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(size));
        write_le16(lfh, static_cast<uint16_t>(name.size()));
        write_le16(lfh, static_cast<uint16_t>(extra.size()));
        lfh.insert(lfh.end(), name.begin(), name.end());
        lfh.insert(lfh.end(), extra.begin(), extra.end());

        if (!write_exact_win(hOut.get(), lfh.data(), lfh.size())) return false;
        cur_offset += lfh.size();
        return true;
    };

    /* Entry 1: fcasset.json */
    {
        WrittenEntry we{};
        if (!write_local_header("fcasset.json", manifest_crc, manifest_json.size(), we) ||
            !write_exact_win(hOut.get(), manifest_json.data(), manifest_json.size())) {
            out_error = "failed writing fcasset.json entry";
            return false;
        }
        cur_offset += manifest_json.size();
        written.push_back(std::move(we));
    }

    /* Entry 2: payload file (streaming) */
    {
        WrittenEntry we{};
        if (!write_local_header(manifest.payload_file, payload_crc, payload_size, we) ||
            !seek_abs(hIn.get(), 0)) {
            out_error = "failed writing payload entry header";
            return false;
        }
        uint64_t left = payload_size;
        while (left > 0) {
            const DWORD chunk = static_cast<DWORD>((std::min)(left, static_cast<uint64_t>(buf.size())));
            if (!read_exact_win(hIn.get(), buf.data(), chunk) ||
                !write_exact_win(hOut.get(), buf.data(), chunk)) {
                out_error = "failed streaming payload into .fcasset";
                return false;
            }
            left -= chunk;
            cur_offset += chunk;
        }
        written.push_back(std::move(we));
    }

    /* Central Directory */
    const uint64_t cd_offset = cur_offset;
    std::vector<uint8_t> cd;
    bool need_zip64_eocd = (cd_offset >= 0xFFFFFFFFULL);
    for (const auto& we : written) {
        const bool need_sz = we.size >= 0xFFFFFFFFULL;
        const bool need_off = we.lh_offset >= 0xFFFFFFFFULL;
        if (need_sz || need_off) need_zip64_eocd = true;

        std::vector<uint8_t> extra;
        if (need_sz || need_off) {
            std::vector<uint8_t> zbody;
            if (need_sz) {
                write_le64(zbody, we.size);
                write_le64(zbody, we.size);
            }
            if (need_off) {
                write_le64(zbody, we.lh_offset);
            }
            write_le16(extra, 0x0001u);
            write_le16(extra, static_cast<uint16_t>(zbody.size()));
            extra.insert(extra.end(), zbody.begin(), zbody.end());
        }

        write_le32(cd, 0x02014B50u);
        write_le16(cd, (need_sz || need_off) ? 45u : 20u);
        write_le16(cd, (need_sz || need_off) ? 45u : 20u);
        write_le16(cd, 0u);
        write_le16(cd, 0u);
        write_le16(cd, 0u);
        write_le16(cd, 0u);
        write_le32(cd, we.crc);
        write_le32(cd, need_sz ? 0xFFFFFFFFu : static_cast<uint32_t>(we.size));
        write_le32(cd, need_sz ? 0xFFFFFFFFu : static_cast<uint32_t>(we.size));
        write_le16(cd, static_cast<uint16_t>(we.name.size()));
        write_le16(cd, static_cast<uint16_t>(extra.size()));
        write_le16(cd, 0u);
        write_le16(cd, 0u);
        write_le16(cd, 0u);
        write_le32(cd, 0u);
        write_le32(cd, need_off ? 0xFFFFFFFFu : static_cast<uint32_t>(we.lh_offset));
        cd.insert(cd.end(), we.name.begin(), we.name.end());
        cd.insert(cd.end(), extra.begin(), extra.end());
    }

    if (!write_exact_win(hOut.get(), cd.data(), cd.size())) {
        out_error = "failed writing central directory";
        return false;
    }
    const uint64_t cd_size = cd.size();
    cur_offset += cd_size;

    if (need_zip64_eocd) {
        const uint64_t z64_eocd_off = cur_offset;
        std::vector<uint8_t> z64;
        write_le32(z64, 0x06064B50u);
        write_le64(z64, 44u);
        write_le16(z64, 45u);
        write_le16(z64, 45u);
        write_le32(z64, 0u);
        write_le32(z64, 0u);
        write_le64(z64, written.size());
        write_le64(z64, written.size());
        write_le64(z64, cd_size);
        write_le64(z64, cd_offset);

        /* ZIP64 EOCD Locator */
        write_le32(z64, 0x07064B50u);
        write_le32(z64, 0u);
        write_le64(z64, z64_eocd_off);
        write_le32(z64, 1u);

        if (!write_exact_win(hOut.get(), z64.data(), z64.size())) {
            out_error = "failed writing ZIP64 EOCD";
            return false;
        }
        cur_offset += z64.size();
    }

    std::vector<uint8_t> eocd;
    write_le32(eocd, 0x06054B50u);
    write_le16(eocd, 0u);
    write_le16(eocd, 0u);
    write_le16(eocd, static_cast<uint16_t>(written.size()));
    write_le16(eocd, static_cast<uint16_t>(written.size()));
    write_le32(eocd, cd_size >= 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_size));
    write_le32(eocd, cd_offset >= 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_offset));
    write_le16(eocd, 0u);
    if (!write_exact_win(hOut.get(), eocd.data(), eocd.size()) || !FlushFileBuffers(hOut.get())) {
        out_error = "failed writing EOCD";
        return false;
    }
    return true;
}

bool create_fcasset_bundle_archive(const std::vector<std::pair<std::string, fs::path>>& sources,
                                   const ExternalAssetManifest&                         manifest_in,
                                   const fs::path&                                      out_archive_path,
                                   ExternalAssetManifest*                               out_manifest,
                                   std::string&                                         out_error) {
    if (sources.empty() || sources.size() > 15u) {
        out_error = "bundle requires 1..15 source files";
        return false;
    }
    ExternalAssetManifest manifest = manifest_in;
    manifest.schema_version = 1;
    manifest.format = "fcasset";
    manifest.asset_id = to_lower_ascii(trim_ascii(manifest.asset_id));
    manifest.files.clear();

    struct PrepFile {
        std::string name;
        fs::path    path;
        uint64_t    size = 0;
        uint32_t    crc = 0;
        std::string sha256;
    };
    std::vector<PrepFile> prep;
    prep.reserve(sources.size());
    std::vector<uint8_t> buf(kStreamChunkBytes);
    uint64_t total_size = 0;
    std::set<std::string> seen;

    for (const auto& [name, src_path] : sources) {
        if (!is_valid_asset_token(name) || to_lower_ascii(name) == "fcasset.json" ||
            to_lower_ascii(name) == "asset.json" || !seen.insert(to_lower_ascii(name)).second) {
            out_error = "invalid or duplicate bundle entry name: " + name;
            return false;
        }
        WinHandle hIn(CreateFileW(src_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!hIn.valid()) {
            out_error = "failed to open bundle source: " + name;
            return false;
        }
        LARGE_INTEGER fsz{};
        if (!GetFileSizeEx(hIn.get(), &fsz) || fsz.QuadPart <= 0) {
            out_error = "invalid bundle source size: " + name;
            return false;
        }
        const uint64_t fsize = static_cast<uint64_t>(fsz.QuadPart);
        StreamSha256 hasher;
        if (!hasher.init()) { out_error = "failed to init SHA256"; return false; }
        uint32_t crc = 0;
        uint64_t rem = fsize;
        while (rem > 0) {
            const DWORD chunk = static_cast<DWORD>((std::min)(rem, static_cast<uint64_t>(buf.size())));
            if (!read_exact_win(hIn.get(), buf.data(), chunk) || !hasher.update(buf.data(), chunk)) {
                out_error = "failed reading/hashing bundle source: " + name;
                return false;
            }
            crc = crc32_update(crc, buf.data(), chunk);
            rem -= chunk;
        }
        uint8_t dig[32]{};
        std::string hex;
        if (!hasher.finish(dig, hex)) { out_error = "failed finalizing SHA256"; return false; }
        total_size += fsize;
        manifest.files.push_back(ExternalAssetFileEntry{name, fsize, hex});
        prep.push_back(PrepFile{name, src_path, fsize, crc, hex});
    }

    if (manifest.payload_file.empty()) manifest.payload_file = prep[0].name;
    manifest.size = total_size;
    manifest.sha256 = compute_bundle_sha256(manifest.files);
    if (manifest.sha256.empty()) {
        out_error = "failed computing canonical bundle SHA-256";
        return false;
    }

    const std::string manifest_json = serialize_asset_manifest_json(manifest);
    const uint32_t manifest_crc = crc32_update(0, reinterpret_cast<const uint8_t*>(manifest_json.data()),
                                               manifest_json.size());

    std::error_code ec;
    if (out_archive_path.has_parent_path()) fs::create_directories(out_archive_path.parent_path(), ec);
    WinHandle hOut(CreateFileW(out_archive_path.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!hOut.valid()) {
        out_error = "failed creating output bundle .fcasset archive";
        return false;
    }

    uint64_t cur_offset = 0;
    struct WrittenEntry {
        std::string name;
        uint32_t    crc = 0;
        uint64_t    size = 0;
        uint64_t    lh_offset = 0;
    };
    std::vector<WrittenEntry> written;

    auto write_lh = [&](const std::string& name, uint32_t crc, uint64_t size, WrittenEntry& we) -> bool {
        we = WrittenEntry{name, crc, size, cur_offset};
        const bool z64 = (size >= 0xFFFFFFFFULL || cur_offset >= 0xFFFFFFFFULL);
        std::vector<uint8_t> extra;
        if (z64) {
            write_le16(extra, 0x0001u);
            write_le16(extra, 16u);
            write_le64(extra, size);
            write_le64(extra, size);
        }
        std::vector<uint8_t> lfh;
        write_le32(lfh, 0x04034B50u);
        write_le16(lfh, z64 ? 45u : 20u);
        write_le16(lfh, 0u);
        write_le16(lfh, 0u);
        write_le16(lfh, 0u);
        write_le16(lfh, 0u);
        write_le32(lfh, crc);
        write_le32(lfh, z64 ? 0xFFFFFFFFu : static_cast<uint32_t>(size));
        write_le32(lfh, z64 ? 0xFFFFFFFFu : static_cast<uint32_t>(size));
        write_le16(lfh, static_cast<uint16_t>(name.size()));
        write_le16(lfh, static_cast<uint16_t>(extra.size()));
        lfh.insert(lfh.end(), name.begin(), name.end());
        lfh.insert(lfh.end(), extra.begin(), extra.end());
        if (!write_exact_win(hOut.get(), lfh.data(), lfh.size())) return false;
        cur_offset += lfh.size();
        return true;
    };

    {
        WrittenEntry we{};
        if (!write_lh("fcasset.json", manifest_crc, manifest_json.size(), we) ||
            !write_exact_win(hOut.get(), manifest_json.data(), manifest_json.size())) {
            out_error = "failed writing fcasset.json entry";
            return false;
        }
        cur_offset += manifest_json.size();
        written.push_back(std::move(we));
    }

    for (const auto& pf : prep) {
        WrittenEntry we{};
        if (!write_lh(pf.name, pf.crc, pf.size, we)) {
            out_error = "failed writing bundle local header: " + pf.name;
            return false;
        }
        WinHandle hIn(CreateFileW(pf.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!hIn.valid()) { out_error = "failed re-opening bundle source: " + pf.name; return false; }
        uint64_t left = pf.size;
        while (left > 0) {
            const DWORD chunk = static_cast<DWORD>((std::min)(left, static_cast<uint64_t>(buf.size())));
            if (!read_exact_win(hIn.get(), buf.data(), chunk) || !write_exact_win(hOut.get(), buf.data(), chunk)) {
                out_error = "failed streaming bundle payload: " + pf.name;
                return false;
            }
            left -= chunk;
            cur_offset += chunk;
        }
        written.push_back(std::move(we));
    }

    const uint64_t cd_offset = cur_offset;
    std::vector<uint8_t> cd;
    bool need_z64_eocd = (cd_offset >= 0xFFFFFFFFULL);
    for (const auto& we : written) {
        const bool need_sz = we.size >= 0xFFFFFFFFULL;
        const bool need_off = we.lh_offset >= 0xFFFFFFFFULL;
        if (need_sz || need_off) need_z64_eocd = true;
        std::vector<uint8_t> extra;
        if (need_sz || need_off) {
            std::vector<uint8_t> zb;
            if (need_sz) { write_le64(zb, we.size); write_le64(zb, we.size); }
            if (need_off) { write_le64(zb, we.lh_offset); }
            write_le16(extra, 0x0001u);
            write_le16(extra, static_cast<uint16_t>(zb.size()));
            extra.insert(extra.end(), zb.begin(), zb.end());
        }
        write_le32(cd, 0x02014B50u);
        write_le16(cd, (need_sz || need_off) ? 45u : 20u);
        write_le16(cd, (need_sz || need_off) ? 45u : 20u);
        write_le16(cd, 0u); write_le16(cd, 0u); write_le16(cd, 0u); write_le16(cd, 0u);
        write_le32(cd, we.crc);
        write_le32(cd, need_sz ? 0xFFFFFFFFu : static_cast<uint32_t>(we.size));
        write_le32(cd, need_sz ? 0xFFFFFFFFu : static_cast<uint32_t>(we.size));
        write_le16(cd, static_cast<uint16_t>(we.name.size()));
        write_le16(cd, static_cast<uint16_t>(extra.size()));
        write_le16(cd, 0u); write_le16(cd, 0u); write_le16(cd, 0u); write_le32(cd, 0u);
        write_le32(cd, need_off ? 0xFFFFFFFFu : static_cast<uint32_t>(we.lh_offset));
        cd.insert(cd.end(), we.name.begin(), we.name.end());
        cd.insert(cd.end(), extra.begin(), extra.end());
    }
    if (!write_exact_win(hOut.get(), cd.data(), cd.size())) { out_error = "failed writing central directory"; return false; }
    const uint64_t cd_size = cd.size();
    cur_offset += cd_size;

    if (need_z64_eocd) {
        const uint64_t z64_off = cur_offset;
        std::vector<uint8_t> z64;
        write_le32(z64, 0x06064B50u); write_le64(z64, 44u);
        write_le16(z64, 45u); write_le16(z64, 45u);
        write_le32(z64, 0u); write_le32(z64, 0u);
        write_le64(z64, written.size()); write_le64(z64, written.size());
        write_le64(z64, cd_size); write_le64(z64, cd_offset);
        write_le32(z64, 0x07064B50u); write_le32(z64, 0u); write_le64(z64, z64_off); write_le32(z64, 1u);
        if (!write_exact_win(hOut.get(), z64.data(), z64.size())) { out_error = "failed writing ZIP64 EOCD"; return false; }
        cur_offset += z64.size();
    }

    std::vector<uint8_t> eocd;
    write_le32(eocd, 0x06054B50u);
    write_le16(eocd, 0u); write_le16(eocd, 0u);
    write_le16(eocd, static_cast<uint16_t>(written.size()));
    write_le16(eocd, static_cast<uint16_t>(written.size()));
    write_le32(eocd, cd_size >= 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_size));
    write_le32(eocd, cd_offset >= 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(cd_offset));
    write_le16(eocd, 0u);
    if (!write_exact_win(hOut.get(), eocd.data(), eocd.size()) || !FlushFileBuffers(hOut.get())) {
        out_error = "failed writing EOCD";
        return false;
    }
    if (out_manifest) *out_manifest = manifest;
    return true;
}

} // namespace fc::assets
