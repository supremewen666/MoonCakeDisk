#pragma once
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <strings.h>

namespace download {
// 文件与对象共享 offset + length 表示；只有在 HTTP 边界才转换成含尾端的闭区间。
struct ByteRange {
    std::uint64_t offset;
    std::uint64_t length;
    std::string inclusive() const {
        // 调用方只对已经裁剪、非空的文件或分片区间生成 HTTP 字段。
        return std::to_string(offset) + "-" + std::to_string(offset + length - 1);
    }
};

enum class Kind { Full, Partial, Unsatisfiable };
struct Selection {
    Kind kind;
    ByteRange bytes;
};

inline Selection select_range(std::string_view header, std::uint64_t size) {
    const Selection full{Kind::Full,{0,size}};
    const Selection none{Kind::Unsatisfiable,{0,0}};
    // 单区间契约：忽略不支持的单位、多区间及格式错误。仅合法但无交集返回 416。
    if (header.size()<7 || strncasecmp(header.data(),"bytes=",6)) return full;
    auto spec = header.substr(6);
    const auto dash = spec.find('-');
    if (dash==spec.npos || spec=="-" || spec.find_first_not_of("0123456789-")!=spec.npos ||
        spec.find('-',dash+1)!=spec.npos) return full;

    // 超长十进制也可能是合法的末端或后缀。先按有效位数比较，再将超出机器
    // 表示范围的值饱和到 UINT64_MAX。项目的文件大小受 PostgreSQL BIGINT 限制。
    auto trim = [](std::string_view s) {
        if (s.empty()) return s;
        auto i=s.find_first_not_of('0');
        return s.substr(i==s.npos ? s.size()-1 : i);
    };
    auto number = [](std::string_view s) {
        std::uint64_t n=0;
        auto result=std::from_chars(s.data(),s.data()+s.size(),n);
        return result.ec==std::errc{} ? n : UINT64_MAX;
    };
    auto left=trim(spec.substr(0,dash)), right=trim(spec.substr(dash+1));
    if (left.empty()) {
        auto count=std::min(size,number(right));
        if (!count) return none;
        return {Kind::Partial,{size-count,count}};
    }
    if (!right.empty() && (left.size()>right.size() ||
        (left.size()==right.size() && left>right))) return full;
    auto begin=number(left);
    if (begin>=size) return none;
    auto last=right.empty() ? size-1 : std::min(number(right),size-1);
    return {Kind::Partial,{begin,last-begin+1}};
}
}
