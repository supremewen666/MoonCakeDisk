#include "../../src/jwt_token_verifier.hpp"
#include "../../src/bearer_token.hpp"

#include <iostream>
#include <limits>
#include <memory>
#include <set>

namespace {
jwt::helper::evp_pkey_handle generate_key() {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* key = nullptr;
    if (!context || EVP_PKEY_keygen_init(context.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), 2048) <= 0 ||
        EVP_PKEY_keygen(context.get(), &key) <= 0) {
        throw std::runtime_error("2.1d · 测试 RSA 密钥生成失败");
    }
    return jwt::helper::evp_pkey_handle(key);
}

std::string public_pem(EVP_PKEY* key) {
    std::unique_ptr<BIO, decltype(&BIO_free)> buffer(BIO_new(BIO_s_mem()), BIO_free);
    if (!buffer || !PEM_write_bio_PUBKEY(buffer.get(), key)) {
        throw std::runtime_error("2.1d · 测试公钥导出失败");
    }
    char* bytes = nullptr;
    const auto length = BIO_get_mem_data(buffer.get(), &bytes);
    return {bytes, static_cast<std::size_t>(length)};
}

std::string describe(AuthResult result) {
    if (auto* id = std::get_if<AuthIdentity>(&result)) return "user_id=" + std::to_string(id->user_id);
    constexpr const char* names[] = {"MalformedToken", "InvalidSignature", "TokenExpired",
        "MissingSubject", "InvalidSubject", "InvalidIssuer", "InvalidAudience", "MissingExpiration"};
    return names[static_cast<int>(std::get<AuthError>(result))];
}
}  // namespace

int main() {
    using namespace std::chrono_literals;
    using enum AuthError;
    const auto key = generate_key();
    const auto pem = public_pem(key.get());
    const jwt::algorithm::rsa signer{key, EVP_sha256, "RS256"};
    const JwtTokenVerifier verifier{pem, "mooncake-auth", "mooncake-disk"};
    const TokenVerifier& port = verifier;
    const auto now = std::chrono::system_clock::now();
    auto base = jwt::create();
    base.set_issuer("mooncake-auth").set_audience("mooncake-disk");
    auto valid = base;
    valid.set_subject("42").set_expires_at(now + 5min);
    const auto token = valid.sign(signer);
    int total = 0, failed = 0;
    auto check = [&](std::string_view label, std::string_view input, AuthResult expected) {
        ++total;
        const auto actual = port.verify(input);
        if (describe(actual) != describe(expected)) {
            ++failed;
            std::cerr << "2.1d · " << label << " 预期 " << describe(expected)
                      << "，实际 " << describe(actual) << "，检查 src/jwt_token_verifier.cpp\n";
        }
    };
    const auto header = "Bearer " + token;
    check("Bearer", extract_bearer_token(header).value(), AuthIdentity{42});
    check("最小 ID", auto(valid).set_subject("1").sign(signer), AuthIdentity{1});
    check("最大 ID", auto(valid).set_subject("9223372036854775807").sign(signer),
          AuthIdentity{std::numeric_limits<std::int64_t>::max()});
    for (auto text : {"", "abc", "42abc", "0", "-42", "+42", " 42", "42 ", "9223372036854775808"}) {
        check(std::string("sub=") + text, auto(valid).set_subject(text).sign(signer), InvalidSubject);
    }
    check("数字类型 sub", auto(valid).set_payload_claim("sub", jwt::claim(picojson::value(std::int64_t{42}))).sign(signer), InvalidSubject);
    check("缺 sub", auto(base).set_expires_at(now + 5min).sign(signer), MissingSubject);
    check("缺 exp", auto(base).set_subject("42").sign(signer), MissingExpiration);
    check("过期", auto(valid).set_expires_at(now - 1min).sign(signer), TokenExpired);
    check("到期边界", auto(valid).set_expires_at(now).sign(signer), TokenExpired);
    check("字符串 exp", auto(valid).set_payload_claim("exp", jwt::claim(std::string("42"))).sign(signer), MalformedToken);
    check("未来 nbf", auto(valid).set_not_before(now + 1min).sign(signer), MalformedToken);
    check("未来 iat", auto(valid).set_issued_at(now + 1min).sign(signer), MalformedToken);
    check("错误签发者", auto(valid).set_issuer("other").sign(signer), InvalidIssuer);
    check("错误受众", auto(valid).set_audience("mail").sign(signer), InvalidAudience);
    check("多个受众", auto(valid).set_payload_claim("aud", jwt::claim(
        std::set<std::string>{"mail", "mooncake-disk"})).sign(signer), AuthIdentity{42});
    check("缺 iss", jwt::create().set_audience("mooncake-disk").set_subject("42")
          .set_expires_at(now + 5min).sign(signer), InvalidIssuer);
    check("缺 aud", jwt::create().set_issuer("mooncake-auth").set_subject("42")
          .set_expires_at(now + 5min).sign(signer), InvalidAudience);
    check("错误公钥", valid.sign(jwt::algorithm::rsa{generate_key(), EVP_sha256, "RS256"}), InvalidSignature);
    check("错误算法", valid.sign(jwt::algorithm::hs256{pem}), InvalidSignature);
    check("无签名", valid.sign(jwt::algorithm::none{}), InvalidSignature);
    auto changed = token;
    auto& first = changed[changed.rfind('.') + 1];
    first = first == 'A' ? 'B' : 'A';
    check("篡改签名", changed, InvalidSignature);
    for (auto input : {"", "broken", "a.b.c", "e30.e30.!", "a.b.c.d"}) {
        check("损坏输入", input, MalformedToken);
    }
    check("非字符串签发者", auto(valid).set_payload_claim("iss", jwt::claim(picojson::value(true))).sign(signer), InvalidIssuer);
    check("非法受众类型", auto(valid).set_payload_claim("aud", jwt::claim(picojson::value(true))).sign(signer), InvalidAudience);
    check("无算法", "e30.e30.AA", MalformedToken);
    check("JSON 损坏", "e30.YQ.AA", MalformedToken);
    check("超长", std::string(8193, 'a'), MalformedToken);
    std::cout << "2.1d · RS256 验收 " << total - failed << "/" << total << '\n';
    return failed != 0;
}
