#pragma once

#include "token_verifier.hpp"
#include <jwt-cpp/jwt.h>

class JwtTokenVerifier final : public TokenVerifier {
public:
    JwtTokenVerifier(const std::string& public_key_pem, std::string issuer, std::string audience);
    [[nodiscard]] AuthResult verify(std::string_view token) const override;

private:
    jwt::algorithm::rsa algorithm_;
    std::string issuer_;
    std::string audience_;
};
