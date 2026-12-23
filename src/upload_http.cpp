#include "upload_http.hpp"
#include "verification.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>

using namespace drogon;

bool valid_upload_id(std::string_view id) {
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? id[i] != '-' : !std::isxdigit(static_cast<unsigned char>(id[i]))) return false;
    }
    return true;
}

namespace {
HttpResponsePtr answer(HttpStatusCode status, const char* code, Json::Value data = {}) {
    Json::Value body;
    body["code"] = code;
    body["message"] = status < 400 ? "success" : code;
    body["data"] = std::move(data);
    auto response = HttpResponse::newHttpJsonResponse(body);
    response->setStatusCode(status);
    response->addHeader("Cache-Control", "no-store");
    return response;
}

HttpResponsePtr rejected(UploadError error, bool part) {
    switch (error) {
        case UploadError::Incomplete: return answer(k409Conflict, "UPLOAD_INCOMPLETE");
        case UploadError::Hidden: return answer(k404NotFound, "UPLOAD_NOT_FOUND");
        case UploadError::ReadOnly: return answer(k403Forbidden, "READ_ONLY");
        case UploadError::Expired: return answer(k410Gone, "UPLOAD_EXPIRED");
        case UploadError::Conflict:
            return answer(k409Conflict, part ? "UPLOAD_PART_CONFLICT" : "UPLOAD_SESSION_CONFLICT");
        case UploadError::BadSize: return answer(k400BadRequest, "INVALID_PART_SIZE");
        case UploadError::BadNumber: return answer(k400BadRequest, "INVALID_PART_NUMBER");
    }
    return answer(k500InternalServerError, "INTERNAL_ERROR");
}

Json::Value parse_object(std::string_view body) {
    Json::CharReaderBuilder builder;
    Json::CharReaderBuilder::strictMode(&builder.settings_);
    builder["stackLimit"] = 16;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Json::Value json;
    try {
        if (body.empty() || !reader->parse(body.data(), body.data()+body.size(), &json, nullptr)
            || !json.isObject()) return {};
        return json;
    } catch (const Json::Exception&) {
        return {};
    }
}

void add_status(Json::Value& data, const VerificationStatus& status) {
    data["verification_status"] = status.state;
    data["verification_revision"] = Json::Int64(status.revision);
    if (!status.error.empty()) data["verification_error"] = status.error;
}

std::optional<UploadLayout> parse_layout(std::string_view body) {
    try {
        const auto json = parse_object(body);
        if (json.size() != 4 || !json["filename"].isString()) return {};
        for (auto field : {"folder_id","file_size_bytes","part_size_bytes"}) {
            if (!json.isMember(field) || !json[field].isInt64() || json[field].type() == Json::realValue)
                return {};
        }
        UploadLayout layout{json["folder_id"].asInt64(), json["filename"].asString(),
                            json["file_size_bytes"].asInt64(), json["part_size_bytes"].asInt64()};
        if (layout.folder <= 0 || layout.bytes < 0 || layout.part_bytes <= 0 ||
            layout.part_bytes > max_part_bytes || layout.count() > max_parts) return {};
        const auto& name = layout.filename;
        if (name == "." || name == ".." || name.find_first_not_of(' ') == std::string::npos ||
            std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127 || c == '/'; }) ||
            std::ranges::count_if(name, [](unsigned char c) { return (c & 0xc0) != 0x80; }) > 255)
            return {};
        return layout;
    } catch (const Json::Exception&) {
        return {};
    }
}
} // namespace

HttpResponsePtr handle_upload(const HttpRequestPtr& request, const UploadTarget& target,
                              std::optional<int> number) {
    Json::Value data;
    data["upload_id"] = target.id;
    if (number) {
        if (request->contentType() != CT_APPLICATION_OCTET_STREAM)
            return answer(k415UnsupportedMediaType, "BINARY_REQUIRED");
        // 不把二进制当作 C 字符串，正文中可能包含任意数量的零字节。
        auto result = upload_part(target, *number, request->body());
        if (!result) return rejected(result.error(), true);
        data["part_number"] = *number;
        data["size_bytes"] = Json::UInt64(request->body().size());
        data["sha256"] = result->sha256;
        return answer(result->created ? k201Created : k200OK, "OK", std::move(data));
    }

    if (request->method() == Post) {
        if (request->contentType() != CT_APPLICATION_JSON)
            return answer(k415UnsupportedMediaType, "JSON_REQUIRED");
        const auto json = parse_object(request->body());
        const bool versioned = json.isMember("expected_revision");
        if (json.size() != (versioned ? 2u : 1u) || !json["file_sha256"].isString())
            return answer(k400BadRequest, "INVALID_VERIFICATION");
        auto digest = json["file_sha256"].asString();
        if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            return answer(k400BadRequest, "INVALID_DIGEST");
        std::ranges::transform(digest, digest.begin(), [](unsigned char c) { return std::tolower(c); });
        std::optional<std::int64_t> revision;
        if (versioned) {
            const auto& value = json["expected_revision"];
            if (!value.isInt64() || value.type() == Json::realValue || value.asInt64() < 0)
                return answer(k400BadRequest, "INVALID_REVISION");
            revision = value.asInt64();
        }
        // 未启用校验线程时不能承诺异步受理，空文件同样适用。
        const char* root = std::getenv("MCD_UPLOAD_DIR");
        if (!root || !*root) return answer(k503ServiceUnavailable, "STORAGE_UNAVAILABLE");
        auto status = complete_upload(target, digest, revision);
        if (!status) return rejected(status.error(), false);
        add_status(data, *status);
        return answer(status->state == "verified" ? k200OK : k202Accepted, "OK", std::move(data));
    }

    std::optional<UploadLayout> create;
    if (request->method() == Put) {
        if (request->contentType() != CT_APPLICATION_JSON)
            return answer(k415UnsupportedMediaType, "JSON_REQUIRED");
        create = parse_layout(request->body());
        if (!create) return answer(k400BadRequest, "INVALID_LAYOUT");
    }
    auto result = upload_session(target, create);
    if (!result) return rejected(result.error(), false);
    add_status(data, result->verification);
    const auto& layout = result->layout;
    data["folder_id"] = Json::Int64(layout.folder);
    data["filename"] = layout.filename;
    data["file_size_bytes"] = Json::Int64(layout.bytes);
    data["part_size_bytes"] = Json::Int64(layout.part_bytes);
    data["total_parts"] = Json::Int64(layout.count());
    data["received_parts"] = Json::Int64(layout.count() - static_cast<std::int64_t>(result->missing.size()));
    data["received_bytes"] = Json::Int64(result->received_bytes);
    data["status"] = result->missing.empty() ? "received" : "uploading";
    data["missing_parts"] = Json::arrayValue;
    for (int index : result->missing) data["missing_parts"].append(index);
    auto response = answer(result->created ? k201Created : k200OK, "OK", std::move(data));
    if (result->created) response->addHeader("Location", request->path());
    return response;
}
