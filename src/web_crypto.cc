#include "xweb/web_crypto.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <memory>

namespace fbx::xweb::web_crypto {

namespace {

const EVP_MD* hashNamed(std::string_view name) {
    if (name == "SHA-1") return EVP_sha1();
    if (name == "SHA-256") return EVP_sha256();
    if (name == "SHA-384") return EVP_sha384();
    if (name == "SHA-512") return EVP_sha512();
    return nullptr;
}

const EVP_CIPHER* cipherFor(std::string_view mode, size_t key_bytes) {
    if (mode == "AES-CBC") return key_bytes == 16 ? EVP_aes_128_cbc() : key_bytes == 24 ? EVP_aes_192_cbc() : key_bytes == 32 ? EVP_aes_256_cbc() : nullptr;
    if (mode == "AES-CTR") return key_bytes == 16 ? EVP_aes_128_ctr() : key_bytes == 24 ? EVP_aes_192_ctr() : key_bytes == 32 ? EVP_aes_256_ctr() : nullptr;
    if (mode == "AES-GCM") return key_bytes == 16 ? EVP_aes_128_gcm() : key_bytes == 24 ? EVP_aes_192_gcm() : key_bytes == 32 ? EVP_aes_256_gcm() : nullptr;
    return nullptr;
}

const unsigned char* bytes(std::string_view s) { return reinterpret_cast<const unsigned char*>(s.data()); }

}  // namespace

std::optional<std::string> digest(std::string_view hash, std::string_view data) {
    const EVP_MD* md = hashNamed(hash);
    if (!md) return std::nullopt;
    std::string out(static_cast<size_t>(EVP_MD_get_size(md)), '\0');
    unsigned int n = 0;
    if (EVP_Digest(data.data(), data.size(), reinterpret_cast<unsigned char*>(out.data()), &n, md, nullptr) != 1) return std::nullopt;
    out.resize(n);
    return out;
}

std::optional<std::string> aes(bool encrypt, std::string_view mode, std::string_view key, std::string_view iv, std::string_view data,
                               std::string_view additional, unsigned tag_bits) {
    const EVP_CIPHER* cipher = cipherFor(mode, key.size());
    if (!cipher) return std::nullopt;
    const bool gcm = mode == "AES-GCM";
    if (gcm ? iv.empty() : iv.size() != 16) return std::nullopt;
    const size_t tag = tag_bits / 8;
    if (gcm && (tag_bits % 8 != 0 || tag < 4 || tag > 16)) return std::nullopt;
    if (gcm && !encrypt && data.size() < tag) return std::nullopt;
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
    if (!ctx || EVP_CipherInit_ex(ctx.get(), cipher, nullptr, nullptr, nullptr, encrypt ? 1 : 0) != 1) return std::nullopt;
    if (gcm && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()), nullptr) != 1) return std::nullopt;
    if (EVP_CipherInit_ex(ctx.get(), nullptr, nullptr, bytes(key), bytes(iv), -1) != 1) return std::nullopt;
    std::string_view body = data;
    if (gcm && !encrypt) {
        body = data.substr(0, data.size() - tag);
        std::string expected(data.substr(data.size() - tag));
        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(tag), expected.data()) != 1) return std::nullopt;
    }
    int n = 0;
    if (gcm && !additional.empty() && EVP_CipherUpdate(ctx.get(), nullptr, &n, bytes(additional), static_cast<int>(additional.size())) != 1)
        return std::nullopt;
    std::string out(body.size() + 32, '\0');
    auto* o = reinterpret_cast<unsigned char*>(out.data());
    int got = 0;
    if (!body.empty() && EVP_CipherUpdate(ctx.get(), o, &got, bytes(body), static_cast<int>(body.size())) != 1) return std::nullopt;
    int last = 0;
    if (EVP_CipherFinal_ex(ctx.get(), o + got, &last) != 1) return std::nullopt;   // (bad padding; a tag that doesn't match)
    out.resize(static_cast<size_t>(got + last));
    if (gcm && encrypt) {
        std::string t(tag, '\0');
        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(tag), t.data()) != 1) return std::nullopt;
        out += t;
    }
    return out;
}

std::optional<std::string> hmac(std::string_view hash, std::string_view key, std::string_view data) {
    const EVP_MD* md = hashNamed(hash);
    if (!md) return std::nullopt;
    std::string out(EVP_MAX_MD_SIZE, '\0');
    unsigned int n = 0;
    if (!HMAC(md, key.data(), static_cast<int>(key.size()), bytes(data), data.size(), reinterpret_cast<unsigned char*>(out.data()), &n))
        return std::nullopt;
    out.resize(n);
    return out;
}

}  // namespace fbx::xweb::web_crypto
