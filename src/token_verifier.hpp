#pragma once

#include <cstdint>
#include <string_view>
#include <variant>

struct AuthIdentity {
    std::int64_t user_id;
};

enum class AuthError {
    MalformedToken,
    InvalidSignature,
    TokenExpired,
    MissingSubject,
    InvalidSubject,
    InvalidIssuer,
    InvalidAudience,
    MissingExpiration
};

// 错误放在首位，默认构造时不会生成已认证身份。
using AuthResult = std::variant<AuthError, AuthIdentity>;

class TokenVerifier {
public:
    virtual ~TokenVerifier() = default;

    // 同步借用去掉 Bearer 前缀的凭证。调用结束后不得保留视图。
    // 签名和必需声明全部通过后，才能从 sub 构造身份。
    [[nodiscard]] virtual AuthResult verify(std::string_view token) const = 0;
};
