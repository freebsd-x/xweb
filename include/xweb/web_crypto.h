#pragma once

// The cryptography under a page's crypto.subtle (Web Cryptography): hashes, AES and HMAC,
// by OpenSSL's libcrypto. The SubtleCrypto interface itself (keys, promises, the checks on
// what's asked) is the script prelude's; this is only the arithmetic, on bytes.

#include <optional>
#include <string>
#include <string_view>

namespace fbx::xweb::web_crypto {

// SHA-1, SHA-256, SHA-384, SHA-512 (as WebCrypto names them): the digest, or nullopt for
// another name.
[[nodiscard]] std::optional<std::string> digest(std::string_view hash, std::string_view data);

// AES-CBC (PKCS#7 padded), AES-CTR (the whole 128-bit block counting) or AES-GCM (the tag,
// `tag_bits` long, after the ciphertext): `data` encrypted or decrypted with `key` (16, 24
// or 32 bytes) and `iv` (the counter block, for CTR; GCM's: any length). nullopt when it
// can't be (a wrong length, bad padding, a tag that doesn't match).
[[nodiscard]] std::optional<std::string> aes(bool encrypt, std::string_view mode, std::string_view key, std::string_view iv,
                                             std::string_view data, std::string_view additional = {}, unsigned tag_bits = 128);

// HMAC with that hash (as digest() names them).
[[nodiscard]] std::optional<std::string> hmac(std::string_view hash, std::string_view key, std::string_view data);

}  // namespace fbx::xweb::web_crypto
