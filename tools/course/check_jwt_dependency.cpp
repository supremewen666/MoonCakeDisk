#include <jwt-cpp/jwt.h>

#include <iostream>

int main() {
    // 仅检查库与加密后端的集成，测试密钥和算法只用于本地自检。
    const jwt::algorithm::hs256 algorithm{"mooncakedisk-dependency-test-only"};
    const auto token = jwt::create().set_subject("42").sign(algorithm);
    const auto decoded = jwt::decode(token);
    std::error_code error;
    jwt::verify().allow_algorithm(algorithm).verify(decoded, error);
    if (error || decoded.get_subject() != "42") {
        std::cerr << "2.1c · jwt-cpp 签名往返失败，预期验签成功且 sub 为 42\n";
        return 1;
    }
}
