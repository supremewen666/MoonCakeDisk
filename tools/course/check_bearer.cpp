#include "../../src/bearer_token.hpp"

#include <iostream>

int main() {
    struct Example {
        std::string_view header;
        std::optional<std::string_view> expected;
    };
    const Example examples[] = {
        {"Bearer abc.def.ghi", "abc.def.ghi"},
        {"bEaReR   another-token", "another-token"},
        {"", std::nullopt},
        {"Basic abc", std::nullopt},
        {"Bearer", std::nullopt},
        {"Bearer   ", std::nullopt},
        {"Bearerabc", std::nullopt},
        {"Bearer\tabc", std::nullopt},
        {"Bearer abc def", std::nullopt},
        {"Bearer abc\tdef", std::nullopt},
        {"Bearer abc\r\n", std::nullopt},
    };
    for (const auto& example : examples) {
        const auto actual = extract_bearer_token(example.header);
        if (actual != example.expected) {
            std::cerr << "待完成 2.1a · src/bearer_token.hpp\n"
                      << "测试输入 [" << example.header << "]\n"
                      << "预期 " << example.expected.value_or("nullopt")
                      << "，实际 " << actual.value_or("nullopt") << '\n';
            return 1;
        }
    }
    std::cout << "通过 2.1a · Bearer 凭证提取。下一步验证 JWT 签名和有效期。\n";
}
