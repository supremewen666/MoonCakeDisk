#include "../../src/token_verifier.hpp"
#include "../../src/bearer_token.hpp"

#include <iostream>
#include <type_traits>

static_assert(std::is_abstract_v<TokenVerifier>);
static_assert(std::has_virtual_destructor_v<TokenVerifier>);
static_assert(std::is_same_v<decltype(AuthIdentity::user_id), std::int64_t>);
static_assert(std::is_same_v<AuthResult, std::variant<AuthError, AuthIdentity>>);

// 仅用于演示调用方如何消费两类结果。测试字符串没有 JWT 语义。
class FakeTokenVerifier final : public TokenVerifier {
public:
    AuthResult verify(std::string_view token) const override {
        if (token == "demo-valid") {
            return AuthIdentity{42};
        }
        if (token == "demo-expired") {
            return AuthError::TokenExpired;
        }
        return AuthError::MalformedToken;
    }
};

int main() {
    const FakeTokenVerifier fake;
    const TokenVerifier& verifier = fake;
    const auto token = extract_bearer_token("Bearer demo-valid");
    if (!token) {
        std::cerr << "2.1b · Bearer demo-valid 提取失败，请复验 2.1a\n";
        return 1;
    }
    const auto result = verifier.verify(*token);
    const auto* identity = std::get_if<AuthIdentity>(&result);
    if (!identity || identity->user_id != 42) {
        std::cerr << "2.1b · demo-valid 应返回用户 42，实际身份缺失或 ID 不匹配\n";
        return 1;
    }
    const auto expired = verifier.verify("demo-expired");
    const auto* error = std::get_if<AuthError>(&expired);
    if (!error || *error != AuthError::TokenExpired) {
        std::cerr << "2.1b · demo-expired 应仅返回 TokenExpired，实际结果不匹配\n";
        return 1;
    }
    if (std::get<AuthError>(AuthResult{}) != AuthError::MalformedToken) {
        std::cerr << "2.1b · 默认结果应为 MalformedToken，请检查 src/token_verifier.hpp\n";
        return 1;
    }
    static_assert(AuthError::MissingSubject != AuthError::InvalidSubject);
    static_assert(AuthError::InvalidSignature != AuthError::MalformedToken);
    std::cout << "通过 2.1b · TokenVerifier 接口与模拟调用。真实 JWT 验签待接入。\n";
}
