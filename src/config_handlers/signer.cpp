#include <array>
#include <cstdio>
#include <stdexcept>
#include <fmt/core.h>
#include <nlohmann/json.hpp>
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include "utils/datetime.hpp"
#include "signer.hpp"

namespace Omni::Config {

static std::string to_hex(const unsigned char* data, unsigned int len) {
    std::string hex;
    hex.reserve(len * 2);
    char buf[3];
    for (unsigned int i = 0; i < len; ++i) {
        std::snprintf(buf, sizeof(buf), "%02x", data[i]);
        hex.append(buf, 2);
    }
    return hex;
}


// Unpadded base64url (RFC 7515), as JWT segments require.
static std::string base64url(const unsigned char* data, size_t len) {
    std::string out(4 * ((len + 2) / 3) + 1, '\0');
    int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(len)
    );
    out.resize(static_cast<size_t>(written));
    while (!out.empty() && out.back() == '=') out.pop_back();
    for (auto& c : out) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    return out;
}

static std::string base64url(const std::string& text) {
    return base64url(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}


static std::string sha512_hex(const std::string& text) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    if (!EVP_Digest(text.data(), text.size(), digest, &digest_len, EVP_sha512(), nullptr)) {
        throw std::runtime_error("SHA-512 digest failed");
    }
    return to_hex(digest, digest_len);
}


// Random (version 4) UUID.
static std::string make_uuid() {
    unsigned char b[16];
    if (RAND_bytes(b, sizeof(b)) != 1) {
        throw std::runtime_error("RAND_bytes failed while generating a request nonce");
    }
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    auto hex = to_hex(b, sizeof(b));
    return fmt::format(
        "{}-{}-{}-{}-{}", hex.substr(0, 8), hex.substr(8, 4), hex.substr(12, 4),
        hex.substr(16, 4), hex.substr(20)
    );
}


HmacSha256Signer::HmacSha256Signer(std::string api_key, std::string secret_key)
:   api_key_(std::move(api_key)),
    secret_key_(std::move(secret_key))
{
}


std::string HmacSha256Signer::sign(const std::string& payload) const {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;

    HMAC(
        EVP_sha256(),
        secret_key_.data(), static_cast<int>(secret_key_.size()),
        reinterpret_cast<const unsigned char*>(payload.data()), payload.size(),
        digest, &digest_len
    );

    return to_hex(digest, digest_len);
}


JwtHs256Signer::JwtHs256Signer(std::string api_key, std::string secret_key)
:   api_key_(std::move(api_key)),
    secret_key_(std::move(secret_key))
{
}


std::string JwtHs256Signer::sign(const std::string& payload) const {
    nlohmann::json claims{
        {"access_key", api_key_},
        {"nonce", make_uuid()},
        {"timestamp", get_curr_tstamp_ms()}
    };
    if (!payload.empty()) {
        claims["query_hash"] = sha512_hex(payload);
        claims["query_hash_alg"] = "SHA512";
    }

    std::string signing_input =
        base64url(R"({"alg":"HS256","typ":"JWT"})") + "." + base64url(claims.dump());

    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    HMAC(
        EVP_sha256(),
        secret_key_.data(), static_cast<int>(secret_key_.size()),
        reinterpret_cast<const unsigned char*>(signing_input.data()), signing_input.size(),
        digest, &digest_len
    );
    return signing_input + "." + base64url(digest, digest_len);
}

} // namespace Omni::Config
