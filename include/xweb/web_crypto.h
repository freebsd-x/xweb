#pragma once

// The cryptography under a page's crypto.subtle (Web Cryptography): hashes, AES, HMAC,
// PBKDF2, HKDF, ECDH, ECDSA and RSA, by OpenSSL's libcrypto. The SubtleCrypto interface itself (keys, promises, the checks on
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

// `length` bytes from a password (PBKDF2) or from another secret (HKDF, RFC 5869). nullopt for
// no rounds, or more bytes than it can give (64 MB; HKDF: 255 hashes).
[[nodiscard]] std::optional<std::string> pbkdf2(std::string_view hash, std::string_view password, std::string_view salt, double rounds, double length);
[[nodiscard]] std::optional<std::string> hkdf(std::string_view hash, std::string_view secret, std::string_view salt, std::string_view info, double length);

// ECDH and ECDSA on P-256, P-384 or P-521 (WebCrypto's namedCurve). A private key is its scalar, big-
// endian and the curve's size; a public one its uncompressed point (04 || x || y).
// nullopt for another curve, or what isn't a key of it.

// A new key pair: the private scalar, then the public point.
[[nodiscard]] std::optional<std::string> ecGenerate(std::string_view curve);
// The point, if it's one on the curve (uncompressed or compressed); given back uncompressed.
[[nodiscard]] std::optional<std::string> ecPoint(std::string_view curve, std::string_view point);
// A SubjectPublicKeyInfo (DER) of an EC key on that curve: its point; and back.
[[nodiscard]] std::optional<std::string> ecFromSpki(std::string_view curve, std::string_view der);
[[nodiscard]] std::optional<std::string> ecToSpki(std::string_view curve, std::string_view point);
// The public point of a private scalar.
[[nodiscard]] std::optional<std::string> ecPublicOf(std::string_view curve, std::string_view scalar);
// The shared secret (the x coordinate of scalar × peer's point).
[[nodiscard]] std::optional<std::string> ecdh(std::string_view curve, std::string_view scalar, std::string_view peer);
// ECDSA: r || s, each the curve's size; and whether that's the public point's signature.
[[nodiscard]] std::optional<std::string> ecdsaSign(std::string_view curve, std::string_view hash, std::string_view scalar, std::string_view data);
[[nodiscard]] bool ecdsaVerify(std::string_view curve, std::string_view hash, std::string_view point, std::string_view signature, std::string_view data);
// A private key in PKCS #8 (DER): the scalar, then the public point, as ecGenerate(); and back.
[[nodiscard]] std::optional<std::string> ecFromPkcs8(std::string_view curve, std::string_view der);
[[nodiscard]] std::optional<std::string> ecToPkcs8(std::string_view curve, std::string_view scalar);

// RSA. A key is DER: a public one SubjectPublicKeyInfo, a private one PKCS #8. Its numbers
// (n, e; and of a private one d, p, q, dp, dq, qi) are given one after the other, each
// big-endian after its length in 4 bytes. nullopt for what isn't such a key.
[[nodiscard]] std::optional<std::string> rsaNumbers(bool secret, std::string_view der);
[[nodiscard]] std::optional<std::string> rsaKey(bool secret, std::string_view numbers);
// A new private key (1024 to 4096 bits), its public exponent big-endian.
[[nodiscard]] std::optional<std::string> rsaGenerate(double bits, std::string_view exponent);
// RSA-OAEP, the hash for the mask as well.
[[nodiscard]] std::optional<std::string> rsaOaep(bool encrypt, std::string_view hash, std::string_view der, std::string_view label, std::string_view data);
// Signatures: PKCS #1 v1.5 (`salt` below 0), or PSS with that many bytes of salt.
[[nodiscard]] std::optional<std::string> rsaSign(std::string_view hash, std::string_view der, double salt, std::string_view data);
[[nodiscard]] bool rsaVerify(std::string_view hash, std::string_view der, double salt, std::string_view signature, std::string_view data);

}  // namespace fbx::xweb::web_crypto
