//
//  image_loader.cpp
//  qrcode_detect_core
//
//  Created by king on 2026/3/23.
//

#include <qrcode_detect/core/AutoBuffer.hpp>
#include <qrcode_detect/core/image_loader.hpp>

#include "base64.hpp"

#include <limits>
#include <opencv2/imgcodecs.hpp>

namespace qrcode {
namespace detect {

std::shared_ptr<cv::Mat> ImageLoader::fromBase64(const std::string &base64_str) {
    if (base64_str.empty()) {
        return nullptr;
    }

    std::string decode_str = common::base64::from_base64(base64_str);
    if (decode_str.empty()) {
        return nullptr;
    }

    return fromBytes(reinterpret_cast<const unsigned char *>(decode_str.data()), decode_str.size());
}

std::shared_ptr<cv::Mat> ImageLoader::fromBuffer(const common::AutoBuffer &buffer) {
    if (buffer.size() == 0) {
        return nullptr;
    }

    return fromBytes(reinterpret_cast<const unsigned char *>(buffer.data()), buffer.size());
}

std::shared_ptr<cv::Mat> ImageLoader::fromBytes(const unsigned char *bytes, std::size_t len) {
    if (bytes == nullptr || len == 0 || len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return nullptr;
    }

    cv::Mat raw(1, static_cast<int>(len), CV_8UC1, const_cast<void *>(static_cast<const void *>(bytes)));
    cv::Mat img = cv::imdecode(raw, cv::IMREAD_COLOR);
    if (img.empty()) {
        return nullptr;
    }

    return std::make_shared<cv::Mat>(std::move(img));
}

std::shared_ptr<cv::Mat> ImageLoader::fromPath(const std::string &path) {
    cv::Mat img = cv::imread(path);
    if (img.empty()) {
        return nullptr;
    }

    return std::make_shared<cv::Mat>(img);
}

}  // namespace detect
}  // namespace qrcode
