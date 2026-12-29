#include "xweb/web_crypto.h"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/obj_mac.h>
#include <openssl/param_build.h>
#include <openssl/x509.h>

#include <climits>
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

std::optional<std::string> pbkdf2(std::string_view hash, std::string_view password, std::string_view salt, double rounds, double length) {
    const EVP_MD* md = hashNamed(hash);
    if (!md || !(rounds >= 1 && rounds <= INT_MAX) || !(length >= 0 && length <= 64e6)) return std::nullopt;
    std::string out(static_cast<size_t>(length), '\0');
    if (out.empty()) return out;
    if (!PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), bytes(salt), static_cast<int>(salt.size()), static_cast<int>(rounds), md,
                           static_cast<int>(out.size()), reinterpret_cast<unsigned char*>(out.data())))
        return std::nullopt;
    return out;
}

std::optional<std::string> hkdf(std::string_view hash, std::string_view secret, std::string_view salt, std::string_view info, double length) {
    const auto prk = hmac(hash, salt, secret);
    if (!prk || !(length >= 0 && length <= 255.0 * static_cast<double>(prk->size()))) return std::nullopt;
    const size_t want = static_cast<size_t>(length);
    std::string out, last;
    for (unsigned char n = 1; out.size() < want; ++n) {
        const auto t = hmac(hash, *prk, last + std::string(info) + static_cast<char>(n));
        if (!t) return std::nullopt;
        out += last = *t;
    }
    out.resize(want);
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

// ── ECDSA ───────────────────────────────────────────────────────────────────────

namespace {

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Digest = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using Signature = std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)>;

// OpenSSL's key of a point, and of its scalar (null: a public key); or null.
Key keyOf(const Curve& c, std::string_view point, const BIGNUM* scalar) {
    const std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> b(OSSL_PARAM_BLD_new(), &OSSL_PARAM_BLD_free);
    Key none(nullptr, &EVP_PKEY_free);
    if (!b || !OSSL_PARAM_BLD_push_utf8_string(b.get(), OSSL_PKEY_PARAM_GROUP_NAME, OBJ_nid2sn(c.nid), 0) ||
        !OSSL_PARAM_BLD_push_octet_string(b.get(), OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) ||
        (scalar && !OSSL_PARAM_BLD_push_BN(b.get(), OSSL_PKEY_PARAM_PRIV_KEY, scalar)))
        return none;
    const std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(b.get()), &OSSL_PARAM_free);
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr), &EVP_PKEY_CTX_free);
    EVP_PKEY* key = nullptr;
    if (!params || !ctx || EVP_PKEY_fromdata_init(ctx.get()) <= 0 ||
        EVP_PKEY_fromdata(ctx.get(), &key, scalar ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, params.get()) <= 0)
        return none;
    return Key(key, &EVP_PKEY_free);
}

Key privateKeyOf(const Curve& c, std::string_view curve, std::string_view scalar) {
    const Group g = groupOf(c);
    const auto point = ecPublicOf(curve, scalar);
    if (!g || !point) return Key(nullptr, &EVP_PKEY_free);
    return keyOf(c, *point, scalarOf(g.get(), c, scalar).get());
}

}  // namespace

std::optional<std::string> ecdsaSign(std::string_view curve, std::string_view hash, std::string_view scalar, std::string_view data) {
    const auto c = curveNamed(curve);
    const EVP_MD* md = hashNamed(hash);
    if (!c || !md) return std::nullopt;
    const Key key = privateKeyOf(*c, curve, scalar);
    const Digest ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    size_t n = 0;
    if (!key || !ctx || EVP_DigestSignInit(ctx.get(), nullptr, md, nullptr, key.get()) <= 0 ||
        EVP_DigestSign(ctx.get(), nullptr, &n, bytes(data), data.size()) <= 0)
        return std::nullopt;
    std::string der(n, '\0');
    if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char*>(der.data()), &n, bytes(data), data.size()) <= 0) return std::nullopt;
    const unsigned char* at = bytes(der);
    const Signature sig(d2i_ECDSA_SIG(nullptr, &at, static_cast<long>(n)), &ECDSA_SIG_free);
    if (!sig) return std::nullopt;
    const auto r = fixed(ECDSA_SIG_get0_r(sig.get()), c->bytes), s = fixed(ECDSA_SIG_get0_s(sig.get()), c->bytes);
    if (!r || !s) return std::nullopt;
    return *r + *s;
}

bool ecdsaVerify(std::string_view curve, std::string_view hash, std::string_view point, std::string_view signature, std::string_view data) {
    const auto c = curveNamed(curve);
    const EVP_MD* md = hashNamed(hash);
    if (!c || !md || signature.size() != 2 * c->bytes) return false;
    const Key key = keyOf(*c, point, nullptr);
    const Digest ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    const Signature sig(ECDSA_SIG_new(), &ECDSA_SIG_free);
    BIGNUM* r = BN_bin2bn(bytes(signature), static_cast<int>(c->bytes), nullptr);
    BIGNUM* s = BN_bin2bn(bytes(signature) + c->bytes, static_cast<int>(c->bytes), nullptr);
    if (!sig || !r || !s || !ECDSA_SIG_set0(sig.get(), r, s)) {
        BN_free(r);
        BN_free(s);
        return false;
    }   // (from here on they're the signature's)
    unsigned char* der = nullptr;
    const int n = i2d_ECDSA_SIG(sig.get(), &der);
    const bool good = n > 0 && key && ctx && EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, key.get()) > 0 &&
                      EVP_DigestVerify(ctx.get(), der, static_cast<size_t>(n), bytes(data), data.size()) == 1;
    OPENSSL_free(der);
    return good;
}

std::optional<std::string> ecFromPkcs8(std::string_view curve, std::string_view der) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    const unsigned char* at = bytes(der);
    const std::unique_ptr<PKCS8_PRIV_KEY_INFO, decltype(&PKCS8_PRIV_KEY_INFO_free)> info(d2i_PKCS8_PRIV_KEY_INFO(nullptr, &at, static_cast<long>(der.size())), &PKCS8_PRIV_KEY_INFO_free);
    if (!info || at != bytes(der) + der.size()) return std::nullopt;
    const Key key(EVP_PKCS82PKEY(info.get()), &EVP_PKEY_free);
    char group[64] = {};
    BIGNUM* d = nullptr;
    if (!key || EVP_PKEY_get_base_id(key.get()) != EVP_PKEY_EC ||
        !EVP_PKEY_get_utf8_string_param(key.get(), OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof group, nullptr) || OBJ_sn2nid(group) != c->nid ||
        !EVP_PKEY_get_bn_param(key.get(), OSSL_PKEY_PARAM_PRIV_KEY, &d))
        return std::nullopt;
    const Num own(d, &BN_clear_free);
    const auto scalar = fixed(own.get(), c->bytes);
    const auto point = scalar ? ecPublicOf(curve, *scalar) : std::nullopt;
    if (!point) return std::nullopt;
    return *scalar + *point;
}

std::optional<std::string> ecToPkcs8(std::string_view curve, std::string_view scalar) {
    const auto c = curveNamed(curve);
    if (!c) return std::nullopt;
    const Key key = privateKeyOf(*c, curve, scalar);
    const std::unique_ptr<PKCS8_PRIV_KEY_INFO, decltype(&PKCS8_PRIV_KEY_INFO_free)> info(key ? EVP_PKEY2PKCS8(key.get()) : nullptr, &PKCS8_PRIV_KEY_INFO_free);
    unsigned char* der = nullptr;
    const int n = info ? i2d_PKCS8_PRIV_KEY_INFO(info.get(), &der) : 0;
    if (n <= 0) return std::nullopt;
    std::string out(reinterpret_cast<const char*>(der), static_cast<size_t>(n));
    OPENSSL_free(der);
    return out;
}

}  // namespace fbx::xweb::web_crypto
