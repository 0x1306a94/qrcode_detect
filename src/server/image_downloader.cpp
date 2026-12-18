//
//  image_downloader.cpp
//  qrcode_detect_server
//
//  Created by king on 2024/3/29.
//

#include "image_downloader.hpp"

#include <hv/HttpClient.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

namespace qrcode {
namespace download {
std::size_t image_from_url(std::string_view url, std::string &body) {
    body.clear();

    struct CompletionState {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        int statusCode = 0;
        std::string body;
    };

    constexpr int kTimeoutSeconds = 10;
    HttpRequestPtr req = std::make_shared<HttpRequest>();
    req->method = HTTP_GET;
    req->url = std::string(url);
    req->timeout = kTimeoutSeconds;
    req->headers["Connection"] = "keep-alive";

    auto state = std::make_shared<CompletionState>();
    int ret = http_client_send_async(req, [state](const HttpResponsePtr &resp) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (resp) {
            state->statusCode = static_cast<int>(resp->status_code);
            if (resp->status_code == HTTP_STATUS_OK && !resp->body.empty()) {
                state->body = std::move(resp->body);
            }
        }
        state->done = true;
        state->cv.notify_one();
    });
    if (ret != 0) {
        return 0;
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, std::chrono::seconds(kTimeoutSeconds + 5), [&state]() { return state->done; })) {
        req->Cancel();
        return 0;
    }

    if (state->statusCode != HTTP_STATUS_OK || state->body.empty()) {
        return 0;
    }

    body = std::move(state->body);
    return body.size();
}
};  // namespace download
};  // namespace qrcode
