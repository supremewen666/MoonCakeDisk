#pragma once

#include "upload.hpp"
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

bool valid_upload_id(std::string_view id);
drogon::HttpResponsePtr handle_upload(const drogon::HttpRequestPtr& request,
                                      const UploadTarget& target, std::optional<int> number);

drogon::HttpResponsePtr handle_publish(const drogon::HttpRequestPtr& request, const UploadTarget& target);
