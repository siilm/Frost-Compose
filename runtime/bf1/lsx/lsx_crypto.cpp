#include "bf1/lsx/lsx_crypto.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace fc::bf1::lsx {

namespace {

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

class AesEcbContext {
public:
    AesEcbContext() = default;
    ~AesEcbContext() {
        if (key_) BCryptDestroyKey(key_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }

    bool init(const std::array<uint8_t, 16>& key) {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) {
            return false;
        }
        if (BCryptSetProperty(
                alg_,
                BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
                static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_ECB)),
                0) != 0) {
            return false;
        }
        if (BCryptGenerateSymmetricKey(
                alg_, &key_, nullptr, 0,
                const_cast<PUCHAR>(key.data()),
                static_cast<ULONG>(key.size()), 0) != 0) {
            return false;
        }
        return true;
    }

    BCRYPT_KEY_HANDLE key_handle() const { return key_; }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
};

} // namespace

std::string to_hex_lower(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2u);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2u]      = kHex[(data[i] >> 4u) & 0x0Fu];
        out[i * 2u + 1u] = kHex[data[i] & 0x0Fu];
    }
    return out;
}

bool from_hex(const std::string& hex, std::vector<uint8_t>& out) {
    if ((hex.size() & 1u) != 0u) return false;
    out.resize(hex.size() / 2u);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = hex_nibble(hex[i * 2u]);
        const int lo = hex_nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string generate_random_hex_key() {
    uint8_t buf[16]{};
    if (BCryptGenRandom(nullptr, buf, sizeof(buf), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        // Fallback deterministic-free mix using QPC + PID + TID if RNG unavailable
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        const uint64_t a = static_cast<uint64_t>(qpc.QuadPart) ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32u);
        const uint64_t b = static_cast<uint64_t>(GetTickCount64()) ^ (static_cast<uint64_t>(GetCurrentThreadId()) << 16u);
        std::memcpy(buf, &a, 8);
        std::memcpy(buf + 8, &b, 8);
    }
    return to_hex_lower(buf, sizeof(buf));
}

bool derive_session_key_from_accepted_response(
    const std::string& accepted_response_hex,
    std::array<uint8_t, 16>& out_key) {
    if (accepted_response_hex.size() < 2u) return false;
    const uint16_t raw_seed =
        static_cast<uint16_t>(
            (static_cast<uint16_t>(static_cast<uint8_t>(accepted_response_hex[0])) << 8u) |
            static_cast<uint16_t>(static_cast<uint8_t>(accepted_response_hex[1])));
    uint32_t state = static_cast<uint32_t>(raw_seed) + 0x3Du;
    for (size_t i = 0; i < out_key.size(); ++i) {
        state = state * 214013u + 2531011u;
        out_key[i] = static_cast<uint8_t>((state >> 16u) & 0xFFu);
    }
    return true;
}

bool encrypt_lsx_hex(
    const std::array<uint8_t, 16>& key,
    const std::string& plaintext,
    std::string& out_hex) {
    AesEcbContext ctx;
    if (!ctx.init(key)) return false;

    const size_t pad = 16u - (plaintext.size() % 16u);
    std::vector<uint8_t> padded(plaintext.size() + pad);
    if (!plaintext.empty()) {
        std::memcpy(padded.data(), plaintext.data(), plaintext.size());
    }
    std::memset(padded.data() + plaintext.size(), static_cast<int>(pad), pad);

    std::vector<uint8_t> ct(padded.size());
    ULONG out_len = 0;
    const NTSTATUS st = BCryptEncrypt(
        ctx.key_handle(),
        padded.data(),
        static_cast<ULONG>(padded.size()),
        nullptr,
        nullptr,
        0,
        ct.data(),
        static_cast<ULONG>(ct.size()),
        &out_len,
        0);
    if (st != 0 || out_len != ct.size()) return false;

    out_hex = to_hex_lower(ct.data(), ct.size());
    return true;
}

bool decrypt_lsx_hex(
    const std::array<uint8_t, 16>& key,
    const std::string& ciphertext_hex,
    std::string& out_plaintext) {
    std::vector<uint8_t> ct;
    if (!from_hex(ciphertext_hex, ct) || ct.empty() || (ct.size() % 16u) != 0u) {
        return false;
    }

    AesEcbContext ctx;
    if (!ctx.init(key)) return false;

    std::vector<uint8_t> pt(ct.size());
    ULONG out_len = 0;
    const NTSTATUS st = BCryptDecrypt(
        ctx.key_handle(),
        ct.data(),
        static_cast<ULONG>(ct.size()),
        nullptr,
        nullptr,
        0,
        pt.data(),
        static_cast<ULONG>(pt.size()),
        &out_len,
        0);
    if (st != 0 || out_len != pt.size()) return false;

    const uint8_t pad = pt.back();
    if (pad < 1u || pad > 16u || pad > pt.size()) return false;
    for (size_t i = pt.size() - pad; i < pt.size(); ++i) {
        if (pt[i] != pad) return false;
    }

    out_plaintext.assign(reinterpret_cast<const char*>(pt.data()), pt.size() - pad);
    return true;
}

} // namespace fc::bf1::lsx
