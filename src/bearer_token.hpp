#pragma once

#include <optional>
#include <string_view>

// 2.1a 输入为 Authorization 的字段值。缺失时传入空字符串。
// TODO 提取 Bearer 后的凭证。方案名忽略 ASCII 大小写，允许一个或多个空格。
// 缺少凭证、方案不符或凭证内含空白时返回 std::nullopt。
// 返回的视图借用原始请求字符串，调用方须保证其生命周期。
inline std::optional<std::string_view> extract_bearer_token(std::string_view header) {
constexpr std::string_view bearer_scheme = "bearer";

    const auto separator_pos = header.find(' ');
    if (separator_pos != bearer_scheme.size()) {
        return std::nullopt;
    }

    for (std::size_t i = 0; i < bearer_scheme.size(); ++i) {
        char ch = header[i];
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch + ('a' - 'A'));
        }
        if (ch != bearer_scheme[i]) {
            return std::nullopt;
        }
    }

    const auto token_pos = header.find_first_not_of(' ', separator_pos + 1);
    if (token_pos == std::string_view::npos) {
        return std::nullopt;
    }

    const auto token = header.substr(token_pos);
    if (token.find_first_of(" \t\r\n\f\v") != std::string_view::npos) {
        return std::nullopt;
    }

    return token;
}
