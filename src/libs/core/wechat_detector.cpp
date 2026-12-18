//
//  wechat_detector.cpp
//  qrcode_detect_core
//
//  Created by king on 2024/3/30.
//

#include "wechat_detector.hpp"

#ifndef SPDLOG_ACTIVE_LEVEL
#define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_TRACE
#endif

#include <spdlog/fmt/chrono.h>
#include <spdlog/spdlog.h>
#include <spdlog/stopwatch.h>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/wechat_qrcode.hpp>

#include <qrcode_detect/core/detect_result.hpp>

#include <algorithm>
#include <cstdint>

using std::chrono::duration_cast;
using std::chrono::milliseconds;

namespace qrcode {
namespace detect {

namespace {

bool isPurePixelNoise(const cv::Mat &grayImage) {
    constexpr int kBlockSize = 32;
    constexpr double kMinNoiseVar = 100.0;
    constexpr double kMaxNoiseCorr = 0.25;
    constexpr double kPixelsPerBlock = static_cast<double>(kBlockSize * kBlockSize);
    constexpr double kPairsPerBlock = static_cast<double>(kBlockSize * (kBlockSize - 1));

    if (grayImage.empty() || grayImage.type() != CV_8UC1 ||
        grayImage.cols < kBlockSize * 2 || grayImage.rows < kBlockSize * 2) {
        return false;
    }

    const int rows = grayImage.rows;
    const int cols = grayImage.cols;
    const int fullYBlocks = rows / kBlockSize;
    const int fullXBlocks = cols / kBlockSize;
    const int totalYBlocks = fullYBlocks + (rows % kBlockSize != 0 ? 1 : 0);
    const int totalXBlocks = fullXBlocks + (cols % kBlockSize != 0 ? 1 : 0);

    for (int by = 0; by < totalYBlocks; ++by) {
        const int y0 = (by < fullYBlocks) ? (by * kBlockSize) : (rows - kBlockSize);
        for (int bx = 0; bx < totalXBlocks; ++bx) {
            const int x0 = (bx < fullXBlocks) ? (bx * kBlockSize) : (cols - kBlockSize);

            uint64_t sum = 0;
            uint64_t sumSq = 0;
            uint64_t diffSqX = 0;
            uint64_t diffSqY = 0;

            for (int y = 0; y < kBlockSize; ++y) {
                const uint8_t *row = grayImage.ptr<uint8_t>(y0 + y) + x0;
                const uint8_t *nextRow = (y + 1 < kBlockSize) ? (grayImage.ptr<uint8_t>(y0 + y + 1) + x0) : nullptr;
                for (int x = 0; x < kBlockSize; ++x) {
                    const int v = row[x];
                    sum += static_cast<uint64_t>(v);
                    sumSq += static_cast<uint64_t>(v * v);
                    if (x + 1 < kBlockSize) {
                        const int dx = v - static_cast<int>(row[x + 1]);
                        diffSqX += static_cast<uint64_t>(dx * dx);
                    }
                    if (nextRow != nullptr) {
                        const int dy = v - static_cast<int>(nextRow[x]);
                        diffSqY += static_cast<uint64_t>(dy * dy);
                    }
                }
            }

            const double mean = static_cast<double>(sum) / kPixelsPerBlock;
            const double variance = static_cast<double>(sumSq) / kPixelsPerBlock - mean * mean;
            if (variance < kMinNoiseVar) {
                return false;
            }

            const double corrX = 1.0 - (static_cast<double>(diffSqX) / kPairsPerBlock) / (2.0 * variance);
            const double corrY = 1.0 - (static_cast<double>(diffSqY) / kPairsPerBlock) / (2.0 * variance);
            if (std::max(corrX, corrY) >= kMaxNoiseCorr) {
                return false;
            }
        }
    }

    return true;
}

}  // namespace

class WechatDetector::Implement {
  public:
    cv::Ptr<cv::wechat_qrcode::WeChatQRCode> detector;
    explicit Implement(const std::string &model_dir) {
        std::string detector_prototxt_path = model_dir + "/detect.prototxt";
        std::string detector_caffe_model_path = model_dir + "/detect.caffemodel";
        std::string super_resolution_prototxt_path = model_dir + "/sr.prototxt";
        std::string super_resolution_caffe_model_path = model_dir + "/sr.caffemodel";
        detector = cv::makePtr<cv::wechat_qrcode::WeChatQRCode>(detector_prototxt_path, detector_caffe_model_path, super_resolution_prototxt_path, super_resolution_caffe_model_path);
        if (!detector) {
            SPDLOG_ERROR("WechatDetector 创建失败");
        }
    }

    ~Implement() {
    }

    std::optional<Result> Detect(const cv::Mat &image, const std::string &traceId) {
        if (!detector) {
            return std::nullopt;
        }

        spdlog::stopwatch sw;

        cv::Mat grayImage;
        if (image.channels() == 1) {
            grayImage = image;
        } else if (image.channels() == 4) {
            cv::cvtColor(image, grayImage, cv::COLOR_BGRA2GRAY);
        } else {
            cv::cvtColor(image, grayImage, cv::COLOR_BGR2GRAY);
        }

        if (isPurePixelNoise(grayImage)) {
            auto elapsed = duration_cast<milliseconds>(sw.elapsed());
            SPDLOG_INFO("[traceId={}] skip pure pixel noise image {}x{}, elapsed: {}", traceId, grayImage.cols, grayImage.rows, elapsed);
            return Result(static_cast<uint64_t>(elapsed.count()));
        }

        std::vector<cv::Mat> points;
        std::vector<std::string> contents = detector->detectAndDecode(grayImage, points);
        auto elapsed = duration_cast<milliseconds>(sw.elapsed());
        sw.reset();
        SPDLOG_INFO("[traceId={}] detect elapsed: {}", traceId, elapsed);
        Result result(static_cast<uint64_t>(elapsed.count()));
        std::vector<Value> values;
        for (int i = 0; i < points.size(); i++) {
            cv::Rect rect = cv::boundingRect(points[i]);
            values.emplace_back(contents[i], detect::Rect(rect.x, rect.y, rect.width, rect.height));
        }

        return Result(static_cast<uint64_t>(elapsed.count()), std::move(values));
    }
};

WechatDetector::WechatDetector(const std::string &model_dir)
    : Detector()
    , m_impl(std::make_unique<Implement>(model_dir)) {
    SPDLOG_TRACE("Create {}", fmt::ptr(this));
}

WechatDetector::~WechatDetector() {
    SPDLOG_TRACE("Destory {}", fmt::ptr(this));
}

std::optional<Result> WechatDetector::detectImpl(const cv::Mat &image, const std::string &traceId) {
    return m_impl->Detect(image, traceId);
}

};  // namespace detect
};  // namespace qrcode
