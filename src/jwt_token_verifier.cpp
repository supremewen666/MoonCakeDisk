#include "jwt_token_verifier.hpp"

#include <charconv>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace {
// 启动时检查可信公钥，避免每个请求重复解析 PEM。配置失败应阻止启动。
jwt::algorithm::rsa load_rs256(const std::string& pem) {
    auto key = jwt::helper::load_public_key_from_string(pem);
    if (EVP_PKEY_base_id(key.get()) != EVP_PKEY_RSA || EVP_PKEY_bits(key.get()) < 2048) {
        throw std::invalid_argument("RS256 requires an RSA key of at least 2048 bits");
    }
    return {std::move(key), EVP_sha256, "RS256"};
}

AuthResult parse_subject(std::string_view subject) {
    std::int64_t user_id{};
    const auto end = subject.data() + subject.size();
    // from_chars 可成功解析数字前缀。还要检查 next == end，避免把 42abc 识别为用户 42。
    const auto [next, error] = std::from_chars(subject.data(), end, user_id);
    if (error != std::errc{} || next != end || user_id <= 0) {
        return AuthError::InvalidSubject;
    }
    return AuthIdentity{user_id};
}
}  // namespace

JwtTokenVerifier::JwtTokenVerifier(const std::string& public_key_pem, std::string issuer,
                                   std::string audience)
    : algorithm_(load_rs256(public_key_pem)), issuer_(std::move(issuer)), audience_(std::move(audience)) {
    if (issuer_.empty() || audience_.empty()) {
        throw std::invalid_argument("JWT issuer and audience are required");
    }
}

AuthResult JwtTokenVerifier::verify(std::string_view token) const {
    using enum AuthError;
    constexpr std::size_t max_token_bytes = 8192;
    constexpr auto alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
    if (token.empty() || token.size() > max_token_bytes ||
        token.find_first_not_of(alphabet) != std::string_view::npos) {
        return MalformedToken;
    }

    try {
        // 解码只得到尚未验证的数据。先拒绝不支持的关键扩展和不同算法，再执行验签。
        const auto decoded = jwt::decode(std::string(token));
        if (!decoded.has_algorithm() || decoded.has_header_claim("crit")) return MalformedToken;
        if (decoded.get_algorithm() != algorithm_.name()) return InvalidSignature;

        // 只用配置的公钥和算法验证原始签名输入，不信任请求指定的密钥。
        const auto encoded = jwt::base::encode<jwt::alphabet::base64url>(decoded.get_signature());
        if (jwt::base::trim<jwt::alphabet::base64url>(encoded) != decoded.get_signature_base64()) {
            return InvalidSignature;
        }
        std::error_code error;
        algorithm_.verify(decoded.get_header_base64() + "." + decoded.get_payload_base64(),
                          decoded.get_signature(), error);
        if (error == jwt::error::signature_verification_error::verifyfinal_failed) return InvalidSignature;
        if (error) throw std::system_error(error);

        // 同一签发方可能给多个系统发令牌。签发者必须匹配，受众集合也必须包含本服务。
        if (!decoded.has_issuer() || decoded.get_payload_claim("iss").get_type() != jwt::json::type::string ||
            decoded.get_issuer() != issuer_) return InvalidIssuer;
        try {
            if (!decoded.has_audience() || !decoded.get_audience().contains(audience_)) return InvalidAudience;
        } catch (const std::bad_cast&) {
            return InvalidAudience;
        }

        // 使用整秒比较，避免将不可信的大整数转换成纳秒时间点。
        if (!decoded.has_expires_at()) return MissingExpiration;
        const auto now = std::chrono::floor<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        if (decoded.get_payload_claim("exp").as_integer() <= now) return TokenExpired;
        for (const auto* name : {"nbf", "iat"}) {
            if (decoded.has_payload_claim(name) && decoded.get_payload_claim(name).as_integer() > now) {
                return MalformedToken;
            }
        }
        if (!decoded.has_subject()) return MissingSubject;
        if (decoded.get_payload_claim("sub").get_type() != jwt::json::type::string) return InvalidSubject;
        return parse_subject(decoded.get_subject());
    } catch (const std::system_error&) {
        throw;
    } catch (const std::bad_cast&) {
        return MalformedToken;
    } catch (const std::invalid_argument&) {
        return MalformedToken;
    } catch (const std::runtime_error&) {
        return MalformedToken;
    }
}
