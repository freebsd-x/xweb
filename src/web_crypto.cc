#include "xweb/web_crypto.h"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/obj_mac.h>
#include <openssl/x509.h>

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

// ── ECDH ────────────────────────────────────────────────────────────────────────

namespace {

struct Curve {
    int nid;
    size_t bytes;
    std::string_view oid;   // its namedCurve's OID, DER (06 len ...)
};

std::optional<Curve> curveNamed(std::string_view name) {
    if (name == "P-256") return Curve{NID_X9_62_prime256v1, 32, std::string_view("\x06\x08\x2a\x86\x48\xce\x3d\x03\x01\x07", 10)};
    if (name == "P-384") return Curve{NID_secp384r1, 48, std::string_view("\x06\x05\x2b\x81\x04\x00\x22", 7)};
    if (name == "P-521") return Curve{NID_secp521r1, 66, std::string_view("\x06\x05\x2b\x81\x04\x00\x23", 7)};
    return std::nullopt;
}

using Group = std::unique_ptr<EC_GROUP, decltype(&EC_GROUP_free)>;
using Point = std::unique_ptr<EC_POINT, decltype(&EC_POINT_free)>;
using Num = std::unique_ptr<BIGNUM, decltype(&BN_clear_free)>;

Group groupOf(const Curve& c) { return Group(EC_GROUP_new_by_curve_name(c.nid), &EC_GROUP_free); }

// The point uncompressed, or nullopt.
std::optional<std::string> encoded(const EC_GROUP* g, const EC_POINT* p) {
    std::string out(1 + 2 * ((EC_GROUP_get_degree(g) + 7) / 8), '\0');
    const size_t n = EC_POINT_point2oct(g, p, POINT_CONVERSION_UNCOMPRESSED, reinterpret_cast<unsigned char*>(out.data()), out.size(), nullptr);
    if (n != out.size()) return std::nullopt;
    return out;
}

// A point of the curve (not the one at infinity), or null.
Point pointOf(const EC_GROUP* g, std::string_view octets) {
    Point p(EC_POINT_new(g), &EC_POINT_free);
    if (!p || octets.empty() || !EC_POINT_oct2point(g, p.get(), bytes(octets), octets.size(), nullptr) || EC_POINT_is_at_infinity(g, p.get()) ||
        EC_POINT_is_on_curve(g, p.get(), nullptr) != 1)
        return Point(nullptr, &EC_POINT_free);
    return p;
}

// A scalar in [1, order − 1], or null.
Num scalarOf(const EC_GROUP* g, const Curve& c, std::string_view s) {
    if (s.size() != c.bytes) return Num(nullptr, &BN_clear_free);
    Num d(BN_bin2bn(bytes(s), static_cast<int>(s.size()), nullptr), &BN_clear_free);
    if (!d || BN_is_zero(d.get()) || BN_cmp(d.get(), EC_GROUP_get0_order(g)) >= 0) return Num(nullptr, &BN_clear_free);
    return d;
}

std::optional<std::string> fixed(const BIGNUM* n, size_t size) {
    std::string out(size, '\0');
    if (BN_bn2binpad(n, reinterpret_cast<unsigned char*>(out.data()), static_cast<int>(size)) != static_cast<int>(size)) return std::nullopt;
    return out;
}

// A DER length.
std::string derLength(size_t n) {
    if (n < 0x80) return std::string(1, static_cast<char>(n));
    if (n < 0x100) return std::string{'\x81', static_cast<char>(n)};
    return std::string{'\x82', static_cast<char>(n >> 8), static_cast<char>(n & 0xff)};
}

}  // namespace

std::optional<std::string> ecGenerate(std::string_view curve) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    Group g = groupOf(*c);
    Num d(BN_secure_new(), &BN_clear_free);
    Point p(g ? EC_POINT_new(g.get()) : nullptr, &EC_POINT_free);
    if (!g || !d || !p) return std::nullopt;
    do {
        if (!BN_priv_rand_range(d.get(), EC_GROUP_get0_order(g.get()))) return std::nullopt;
    } while (BN_is_zero(d.get()));
    if (!EC_POINT_mul(g.get(), p.get(), d.get(), nullptr, nullptr, nullptr)) return std::nullopt;
    auto priv = fixed(d.get(), c->bytes);
    auto pub = encoded(g.get(), p.get());
    if (!priv || !pub) return std::nullopt;
    return *priv + *pub;
}

std::optional<std::string> ecPoint(std::string_view curve, std::string_view point) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    Group g = groupOf(*c);
    if (!g) return std::nullopt;
    Point p = pointOf(g.get(), point);
    if (!p) return std::nullopt;
    return encoded(g.get(), p.get());
}

std::optional<std::string> ecFromSpki(std::string_view curve, std::string_view der) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    const unsigned char* at = bytes(der);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(d2i_PUBKEY(nullptr, &at, static_cast<long>(der.size())), &EVP_PKEY_free);
    if (!key || at != bytes(der) + der.size() || EVP_PKEY_get_base_id(key.get()) != EVP_PKEY_EC) return std::nullopt;
    char group[64] = {};
    if (!EVP_PKEY_get_utf8_string_param(key.get(), OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof group, nullptr) || OBJ_sn2nid(group) != c->nid)
        return std::nullopt;
    unsigned char point[1 + 2 * 66];
    size_t n = 0;
    if (!EVP_PKEY_get_octet_string_param(key.get(), OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, point, sizeof point, &n)) return std::nullopt;
    return ecPoint(curve, std::string_view(reinterpret_cast<const char*>(point), n));
}

std::optional<std::string> ecToSpki(std::string_view curve, std::string_view point) {
    const auto c = curveNamed(curve);
    const auto p = c ? ecPoint(curve, point) : std::nullopt;
    if (!p) return std::nullopt;
    static constexpr std::string_view kEcPublicKey("\x06\x07\x2a\x86\x48\xce\x3d\x02\x01", 9);
    const std::string alg = std::string(kEcPublicKey) + std::string(c->oid);
    const std::string algorithm = "\x30" + derLength(alg.size()) + alg;
    const std::string bits = "\x03" + derLength(p->size() + 1) + std::string(1, '\0') + *p;
    const std::string body = algorithm + bits;
    return "\x30" + derLength(body.size()) + body;
}

std::optional<std::string> ecPublicOf(std::string_view curve, std::string_view scalar) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    Group g = groupOf(*c);
    if (!g) return std::nullopt;
    Num d = scalarOf(g.get(), *c, scalar);
    Point p(EC_POINT_new(g.get()), &EC_POINT_free);
    if (!d || !p || !EC_POINT_mul(g.get(), p.get(), d.get(), nullptr, nullptr, nullptr)) return std::nullopt;
    return encoded(g.get(), p.get());
}

std::optional<std::string> ecdh(std::string_view curve, std::string_view scalar, std::string_view peer) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    Group g = groupOf(*c);
    if (!g) return std::nullopt;
    Num d = scalarOf(g.get(), *c, scalar);
    Point q = pointOf(g.get(), peer);
    Point r(EC_POINT_new(g.get()), &EC_POINT_free);
    Num x(BN_new(), &BN_clear_free);
    if (!d || !q || !r || !x || !EC_POINT_mul(g.get(), r.get(), nullptr, q.get(), d.get(), nullptr) || EC_POINT_is_at_infinity(g.get(), r.get()) ||
        !EC_POINT_get_affine_coordinates(g.get(), r.get(), x.get(), nullptr, nullptr))
        return std::nullopt;
    return fixed(x.get(), c->bytes);
}

}  // namespace fbx::xweb::web_crypto
