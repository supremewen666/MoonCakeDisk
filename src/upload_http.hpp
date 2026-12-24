#pragma once

#include "upload.hpp"
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

bool valid_upload_id(std::string_view id);
drogon::HttpResponsePtr handle_upload(const drogon::HttpRequestPtr& request,
                                      const UploadTarget& target, std::optional<int> number);

drogon::HttpResponsePtr handle_publish(const drogon::HttpRequestPtr& request, const UploadTarget& target);

// 异步上传的第一段在数据库队列预留，第二段由调用者重新入队。
using FinishPart = std::function<drogon::HttpResponsePtr()>;
drogon::HttpResponsePtr start_remote_part(const drogon::HttpRequestPtr&, const UploadTarget&, int,
                                          std::function<void(FinishPart)> resume);
