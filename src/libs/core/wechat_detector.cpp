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
#include <queue>
#include <utility>
#include <vector>

using std::chrono::duration_cast;
using std::chrono::milliseconds;

namespace qrcode {
namespace detect {

namespace {

constexpr int kNoiseBlockSize = 32;

bool isNoiseBlock(const cv::Mat &grayImage, int x0, int y0) {
    constexpr double kMinNoiseVar = 100.0;
    constexpr double kMaxNoiseCorr = 0.25;
    constexpr double kPixelsPerBlock = static_cast<double>(kNoiseBlockSize * kNoiseBlockSize);
    constexpr double kPairsPerBlock = static_cast<double>(kNoiseBlockSize * (kNoiseBlockSize - 1));

    uint64_t sum = 0;
    uint64_t sumSq = 0;
    uint64_t diffSqX = 0;
    uint64_t diffSqY = 0;

    for (int y = 0; y < kNoiseBlockSize; ++y) {
        const uint8_t *row = grayImage.ptr<uint8_t>(y0 + y) + x0;
        const uint8_t *nextRow = (y + 1 < kNoiseBlockSize) ? (grayImage.ptr<uint8_t>(y0 + y + 1) + x0) : nullptr;
        for (int x = 0; x < kNoiseBlockSize; ++x) {
            const int v = row[x];
            sum += static_cast<uint64_t>(v);
            sumSq += static_cast<uint64_t>(v * v);
            if (x + 1 < kNoiseBlockSize) {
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
    return std::max(corrX, corrY) < kMaxNoiseCorr;
}

enum class NoiseDecision {
    Normal,
    PureNoise,
    NoisyWithRois,
};

struct NoiseAnalysis {
    NoiseDecision decision = NoiseDecision::Normal;
    std::vector<cv::Rect> rois;
};

NoiseAnalysis analyzePixelNoise(const cv::Mat &grayImage) {
    NoiseAnalysis analysis;
    if (grayImage.empty() || grayImage.type() != CV_8UC1 ||
        grayImage.cols < kNoiseBlockSize * 2 || grayImage.rows < kNoiseBlockSize * 2) {
        return analysis;
    }

    const int rows = grayImage.rows;
    const int cols = grayImage.cols;
    const int fullYBlocks = rows / kNoiseBlockSize;
    const int fullXBlocks = cols / kNoiseBlockSize;
    const int totalYBlocks = fullYBlocks + (rows % kNoiseBlockSize != 0 ? 1 : 0);
    const int totalXBlocks = fullXBlocks + (cols % kNoiseBlockSize != 0 ? 1 : 0);
    const auto blockStartY = [fullYBlocks, rows](int by) {
        return (by < fullYBlocks) ? (by * kNoiseBlockSize) : (rows - kNoiseBlockSize);
    };
    const auto blockStartX = [fullXBlocks, cols](int bx) {
        return (bx < fullXBlocks) ? (bx * kNoiseBlockSize) : (cols - kNoiseBlockSize);
    };

    // Fast strided pre-check (up to 4x4 blocks) so normal images exit in microseconds
    const int sampleY = std::min(4, totalYBlocks);
    const int sampleX = std::min(4, totalXBlocks);
    int sampledNoise = 0;
    const int sampledTotal = sampleY * sampleX;
    for (int sy = 0; sy < sampleY; ++sy) {
        const int by = (sampleY == 1) ? 0 : (sy * (totalYBlocks - 1)) / (sampleY - 1);
        const int y0 = blockStartY(by);
        for (int sx = 0; sx < sampleX; ++sx) {
            const int bx = (sampleX == 1) ? 0 : (sx * (totalXBlocks - 1)) / (sampleX - 1);
            if (isNoiseBlock(grayImage, blockStartX(bx), y0)) {
                sampledNoise++;
            }
        }
    }
    if (sampledNoise * 2 < sampledTotal) {
        return analysis;
    }

    const int totalBlocks = totalYBlocks * totalXBlocks;
    std::vector<uint8_t> structured(static_cast<std::size_t>(totalBlocks), 0);
    int structuredCount = 0;
    for (int by = 0; by < totalYBlocks; ++by) {
        const int y0 = blockStartY(by);
        for (int bx = 0; bx < totalXBlocks; ++bx) {
            if (!isNoiseBlock(grayImage, blockStartX(bx), y0)) {
                structured[static_cast<std::size_t>(by * totalXBlocks + bx)] = 1;
                structuredCount++;
            }
        }
    }

    if (structuredCount == 0) {
        analysis.decision = NoiseDecision::PureNoise;
        return analysis;
    }

    if (structuredCount * 10 > totalBlocks * 3) {
        return analysis;
    }

    std::vector<uint8_t> visited(static_cast<std::size_t>(totalBlocks), 0);
    std::vector<cv::Rect> rois;
    std::queue<std::pair<int, int>> queue;

    for (int by = 0; by < totalYBlocks; ++by) {
        for (int bx = 0; bx < totalXBlocks; ++bx) {
            const std::size_t idx = static_cast<std::size_t>(by * totalXBlocks + bx);
            if (!structured[idx] || visited[idx]) {
                continue;
            }

            int minX = cols;
            int minY = rows;
            int maxX = 0;
            int maxY = 0;

            visited[idx] = 1;
            queue.push({bx, by});
            while (!queue.empty()) {
                const auto [cx, cy] = queue.front();
                queue.pop();

                const int px = blockStartX(cx);
                const int py = blockStartY(cy);
                minX = std::min(minX, px);
                minY = std::min(minY, py);
                maxX = std::max(maxX, px + kNoiseBlockSize);
                maxY = std::max(maxY, py + kNoiseBlockSize);

                for (int dy = -2; dy <= 2; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= totalYBlocks) {
                        continue;
                    }
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= totalXBlocks) {
                            continue;
                        }
                        const std::size_t nIdx = static_cast<std::size_t>(ny * totalXBlocks + nx);
                        if (structured[nIdx] && !visited[nIdx]) {
                            visited[nIdx] = 1;
                            queue.push({nx, ny});
                        }
                    }
                }
            }

            const int x0 = std::max(0, minX - kNoiseBlockSize);
            const int y0 = std::max(0, minY - kNoiseBlockSize);
            const int x1 = std::min(cols, maxX + kNoiseBlockSize);
            const int y1 = std::min(rows, maxY + kNoiseBlockSize);
            rois.emplace_back(x0, y0, x1 - x0, y1 - y0);
        }
    }

    // Merge overlapping padded ROIs to keep detections disjoint
    bool merged = true;
    while (merged) {
        merged = false;
        for (std::size_t i = 0; i < rois.size() && !merged; ++i) {
            for (std::size_t j = i + 1; j < rois.size(); ++j) {
                if ((rois[i] & rois[j]).area() > 0) {
                    rois[i] = rois[i] | rois[j];
                    rois.erase(rois.begin() + static_cast<std::ptrdiff_t>(j));
                    merged = true;
                    break;
                }
            }
        }
    }

    if (rois.empty()) {
        analysis.decision = NoiseDecision::PureNoise;
        return analysis;
    }

    int64_t totalRoiArea = 0;
    for (const auto &roi : rois) {
        totalRoiArea += static_cast<int64_t>(roi.width) * roi.height;
    }
    const int64_t imageArea = static_cast<int64_t>(cols) * rows;
    if (rois.size() > 16 || totalRoiArea * 2 > imageArea) {
        return analysis;
    }

    analysis.decision = NoiseDecision::NoisyWithRois;
    analysis.rois = std::move(rois);
    return analysis;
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

        const auto noiseAnalysis = analyzePixelNoise(grayImage);
        if (noiseAnalysis.decision == NoiseDecision::PureNoise) {
            auto elapsed = duration_cast<milliseconds>(sw.elapsed());
            SPDLOG_INFO("[traceId={}] skip pure pixel noise image {}x{}, elapsed: {}", traceId, grayImage.cols, grayImage.rows, elapsed);
            return Result(static_cast<uint64_t>(elapsed.count()));
        }

        if (noiseAnalysis.decision == NoiseDecision::NoisyWithRois) {
            std::vector<Value> values;
            for (const auto &roi : noiseAnalysis.rois) {
                std::vector<cv::Mat> roiPoints;
                std::vector<std::string> roiContents = detector->detectAndDecode(grayImage(roi), roiPoints);
                for (std::size_t i = 0; i < roiPoints.size(); ++i) {
                    cv::Rect rect = cv::boundingRect(roiPoints[i]);
                    values.emplace_back(std::move(roiContents[i]),
                                        detect::Rect(roi.x + rect.x, roi.y + rect.y, rect.width, rect.height));
                }
            }
            auto elapsed = duration_cast<milliseconds>(sw.elapsed());
            SPDLOG_INFO("[traceId={}] detect noisy image via {} ROI(s), elapsed: {}", traceId, noiseAnalysis.rois.size(), elapsed);
            return Result(static_cast<uint64_t>(elapsed.count()), std::move(values));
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
