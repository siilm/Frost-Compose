#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fc::bf1::lsx {

// OriginSDK v3 LSX default handshake AES-128 key ({0x00 .. 0x0F}).
inline constexpr std::array<uint8_t, 16> kHandshakeKey = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F
};

// Hex encoding/decoding (lowercase).
std::string to_hex_lower(const uint8_t* data, size_t len);
bool from_hex(const std::string& hex, std::vector<uint8_t>& out);

// Generate random 32-char lowercase hex challenge key (16 random bytes via BCryptGenRandom).
std::string generate_random_hex_key();

// OriginSDK v3 session key derivation (verified bit-for-bit against dbdata.dll 0x18005509A..0x18005510A):
//   raw_seed = (uint16_t(accepted_response[0]) << 8) | uint16_t(accepted_response[1])
//   s = raw_seed + 0x3D
//   16x MSVC LCG: s = s * 214013u + 2531011u; out[i] = (s >> 16) & 0xFF
bool derive_session_key_from_accepted_response(
    const std::string& accepted_response_hex,
    std::array<uint8_t, 16>& out_key);

// AES-128-ECB + PKCS#7 encryption -> lowercase hex string (via Windows CNG bcrypt.dll).
bool encrypt_lsx_hex(
    const std::array<uint8_t, 16>& key,
    const std::string& plaintext,
    std::string& out_hex);

// Lowercase hex string -> AES-128-ECB + PKCS#7 decryption -> plaintext string.
bool decrypt_lsx_hex(
    const std::array<uint8_t, 16>& key,
    const std::string& ciphertext_hex,
    std::string& out_plaintext);

} // namespace fc::bf1::lsx
