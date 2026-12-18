//
//  detect_handler.cpp
//  qrcode_detect_server
//
//  Created by king on 2024/3/29.
//

#include "detect_handler.hpp"

#ifndef SPDLOG_ACTIVE_LEVEL
#define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_TRACE
#endif

#include <spdlog/fmt/chrono.h>
#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>
#include <spdlog/stopwatch.h>

#include <hv/HttpContext.h>
#include <hv/HttpService.h>
#include <hv/json.hpp>

#include "common_handler.hpp"
#include "ordered_worker_pool.hpp"

#include "../MD5.h"
#include "../image_downloader.hpp"
#include "../metrics.hpp"
#include "../reqparmas.hpp"
#include "../server_context.hpp"

#include <qrcode_detect/core/AutoBuffer.hpp>
#include <qrcode_detect/core/detect_result.hpp>
#include <qrcode_detect/core/detector.hpp>
#include <qrcode_detect/core/image_loader.hpp>
#include <qrcode_detect/core/sliding_window_detector.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <vector>

namespace fs = std::filesystem;

using std::chrono::duration_cast;
using std::chrono::milliseconds;

namespace handler {

// Simple hash function for cache key
static std::string computeCacheKey(const std::string &url, int type, int maxWindowSize, float overlapRatio) {
    std::string data = url + "|" + std::to_string(type) + "|" + std::to_string(maxWindowSize) + "|" + std::to_string(overlapRatio);

    // Use MD5 for cache key
    MD5 md5;
    MD5_CTX ctx;
    md5.MD5Init(&ctx);
    md5.MD5Update(&ctx, (unsigned char *)data.data(), static_cast<unsigned int>(data.size()));
    unsigned char digest[16];
    md5.MD5Final(digest, &ctx);

    char hex[33];
    for (int i = 0; i < 16; i++) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    hex[32] = '\0';
    return std::string(hex);
}

static bool loadCache(const std::string &cacheDir, const std::string &cacheKey, const std::string &traceId, qrcode::detect::Result &result) {
    if (cacheDir.empty()) {
        return false;
    }

    auto cachePath = fs::path(cacheDir) / (cacheKey + ".json");
    if (!fs::exists(cachePath)) {
        return false;
    }

    try {
        std::ifstream file(cachePath);
        if (!file.is_open()) {
            return false;
        }
        nlohmann::json j;
        file >> j;
        ns::from_json(j, result);
        SPDLOG_INFO("[traceId={}] cache hit: {}", traceId, cacheKey);
        return true;
    } catch (const std::exception &err) {
        SPDLOG_WARN("[traceId={}] load cache failed: {} - {}", traceId, cachePath.string(), err.what());
        return false;
    }
}

static bool saveCache(const std::string &cacheDir, const std::string &cacheKey, const std::string &traceId, const qrcode::detect::Result &result) {
    if (cacheDir.empty()) {
        return false;
    }

    try {
        // Create cache directory if not exists
        if (!fs::exists(cacheDir)) {
            fs::create_directories(cacheDir);
        }

        auto cachePath = fs::path(cacheDir) / (cacheKey + ".json");
        nlohmann::json j;
        ns::to_json(j, result);
        std::ofstream file(cachePath);
        file << j.dump(2);
        SPDLOG_INFO("[traceId={}] cache saved: {}", traceId, cacheKey);
        return true;
    } catch (const std::exception &err) {
        SPDLOG_WARN("[traceId={}] save cache failed: {} - {}", traceId, cacheKey, err.what());
        return false;
    }
}

static std::string generateTraceId() {
    static constexpr char charset[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    thread_local std::mt19937 generator(std::random_device{}());
    std::uniform_int_distribution<std::size_t> distribution(0, sizeof(charset) - 2);

    std::string traceId;
    traceId.reserve(48);
    for (int index = 0; index < 16; ++index) {
        traceId.push_back(charset[distribution(generator)]);
    }

    auto now = std::chrono::system_clock::now();
    auto timestamp = duration_cast<milliseconds>(now.time_since_epoch()).count();
    traceId += std::to_string(timestamp);
    return traceId;
}

static std::string getOrCreateTraceId(const HttpContextPtr &ctx) {
    auto traceId = ctx->request->GetHeader("x-traceid");
    if (traceId.empty()) {
        traceId = generateTraceId();
    }

    ctx->response->SetHeader("x-traceid", traceId);
    return traceId;
}

class ScopedTimer {
  public:
    explicit ScopedTimer(std::optional<uint64_t> &target)
        : target_(target) {
    }

    ~ScopedTimer() {
        target_ = duration_cast<milliseconds>(sw_.elapsed()).count();
    }

    ScopedTimer(const ScopedTimer &) = delete;
    ScopedTimer &operator=(const ScopedTimer &) = delete;

  private:
    spdlog::stopwatch sw_;
    std::optional<uint64_t> &target_;
};

class TaskTimingLogger {
  public:
    TaskTimingLogger(const std::string &traceId, const std::string &source, std::string detail)
        : traceId_(traceId)
        , source_(source)
        , detail_(std::move(detail)) {
    }

    TaskTimingLogger(const TaskTimingLogger &) = delete;
    TaskTimingLogger &operator=(const TaskTimingLogger &) = delete;

    ~TaskTimingLogger() {
        timings.totalMs = duration_cast<milliseconds>(total_.elapsed()).count();
        SPDLOG_INFO("[traceId={}] task timings source={} cache_hit={} create_detector={}ms cache_lookup={}ms download={}ms decode={}ms detect={}ms cache_save={}ms total={}ms detail={}",
                    traceId_,
                    source_,
                    timings.cacheHit ? "true" : "false",
                    timings.createDetectorMs.value_or(0),
                    timings.cacheLookupMs.value_or(0),
                    timings.downloadMs.value_or(0),
                    timings.decodeMs.value_or(0),
                    timings.detectMs.value_or(0),
                    timings.cacheSaveMs.value_or(0),
                    timings.totalMs,
                    detail_);
        Metrics::instance().observe(source_, timings);
    }

    StageTimings timings;

  private:
    std::string traceId_;
    std::string source_;
    std::string detail_;
    spdlog::stopwatch total_;
};

static qrcode::detect::ImageColorMode colorModeForDetector(qrcode::detect::DetectorType type) {
    return type == qrcode::detect::DetectorType::YoloV3
               ? qrcode::detect::ImageColorMode::Color
               : qrcode::detect::ImageColorMode::Grayscale;
}

std::shared_ptr<qrcode::detect::Detector> DetectorFactory(qrcode::detect::DetectorType type,
                                                          const context::Context &ctx,
                                                          int maxWindowSize = 0,
                                                          float overlapRatio = 0.2f) {
    auto detector = ctx.GetDetector(type);
    if (!detector) {
        return nullptr;
    }

    // Wrap with sliding window detector if maxWindowSize > 0
    if (maxWindowSize > 0) {
        detector = std::make_shared<qrcode::detect::SlidingWindowDetector>(std::move(detector), maxWindowSize, overlapRatio);
    }

    return detector;
}

int Detect::detect(const HttpContextPtr &ctx) {
    const auto traceId = getOrCreateTraceId(ctx);
    const auto &json = ctx->request->GetJson();
    reqparmas::DetectRequest params;
    std::vector<const std::string *> base64Items;
    try {
        ns::from_json(json, params);
        if (json.contains("base64") && json["base64"].is_array()) {
            const auto &base64Array = json["base64"];
            base64Items.reserve(base64Array.size());
            for (const auto &item : base64Array) {
                base64Items.push_back(&item.get_ref<const std::string &>());
            }
        }
    } catch (const std::exception &err) {
        SPDLOG_ERROR("[traceId={}] {}", traceId, err.what());
        return SendFail(ctx, 400, err.what());
    }

    auto currentContext = context::Context::Current();
    if (!currentContext) {
        SPDLOG_ERROR("[traceId={}] context not initialized", traceId);
        return SendFail(ctx, 500, "context not initialized");
    }

    do {
        if (params.url.empty()) {
            break;
        }

        std::string cacheDir = currentContext->GetCacheDir();
        bool useCache = !cacheDir.empty() && params.cache;

        try {
            auto results = currentContext->GetDetectWorkerPool().run(
                params.url.size(),
                [&](std::size_t index) {
                    const auto &url = params.url[index];
                    if (!(url.find("http://") == 0 || url.find("https://") == 0)) {
                        SPDLOG_ERROR("[traceId={}] url 非法 {}", traceId, url);
                        return qrcode::detect::Result(0u);
                    }

                    TaskTimingLogger logger(traceId, "url", url);

                    std::string cacheKey;
                    if (useCache) {
                        qrcode::detect::Result cachedResult{0};
                        bool hit = false;
                        {
                            ScopedTimer timer(logger.timings.cacheLookupMs);
                            cacheKey = computeCacheKey(url, static_cast<int>(params.type), params.maxWindowSize, params.overlapRatio);
                            hit = loadCache(cacheDir, cacheKey, traceId, cachedResult);
                        }
                        if (hit) {
                            logger.timings.cacheHit = true;
                            return cachedResult;
                        }
                    }

                    qrcode::common::AutoBuffer buffer;
                    std::size_t size = 0;
                    {
                        ScopedTimer timer(logger.timings.downloadMs);
                        size = qrcode::download::image_from_url(url, buffer);
                    }

                    if (size == 0) {
                        SPDLOG_WARN("[traceId={}] download failed or empty: {}", traceId, url);
                        return qrcode::detect::Result(0u);
                    }

                    std::shared_ptr<cv::Mat> image;
                    {
                        ScopedTimer timer(logger.timings.decodeMs);
                        image = qrcode::detect::ImageLoader::fromBuffer(buffer, colorModeForDetector(params.type));
                    }

                    if (!image) {
                        SPDLOG_ERROR("[traceId={}] image decode fail", traceId);
                        return qrcode::detect::Result(0u);
                    }

                    std::shared_ptr<qrcode::detect::Detector> detector;
                    {
                        ScopedTimer timer(logger.timings.createDetectorMs);
                        detector = DetectorFactory(params.type, *currentContext, params.maxWindowSize, params.overlapRatio);
                    }

                    if (!detector) {
                        SPDLOG_ERROR("[traceId={}] detector type 非法 {}", traceId, static_cast<int>(params.type));
                        return qrcode::detect::Result(0u);
                    }

                    std::optional<qrcode::detect::Result> result;
                    {
                        ScopedTimer timer(logger.timings.detectMs);
                        result = detector->detect(image, traceId);
                    }

                    if (!result) {
                        return qrcode::detect::Result(0u);
                    }

                    if (useCache) {
                        ScopedTimer timer(logger.timings.cacheSaveMs);
                        saveCache(cacheDir, cacheKey, traceId, result.value());
                    }
                    return result.value();
                });
            return SendSuccess(ctx, results);
        } catch (const std::exception &err) {
            SPDLOG_ERROR("[traceId={}] {}", traceId, err.what());
            return SendFail(ctx, 400, err.what());
        }
    } while (0);

    do {
        if (base64Items.empty()) {
            break;
        }

        if (params.type < qrcode::detect::DetectorType::Wechat || params.type > qrcode::detect::DetectorType::ZBar) {
            SPDLOG_ERROR("[traceId={}] create detector fial type: {}", traceId, static_cast<int>(params.type));
            auto msg = fmt::format("create detector fial type: {}", static_cast<int>(params.type));
            return SendFail(ctx, 400, msg);
        }

        try {
            auto results = currentContext->GetDetectWorkerPool().run(
                base64Items.size(),
                [&](std::size_t index) {
                    TaskTimingLogger logger(traceId, "base64", std::to_string(index));

                    std::shared_ptr<cv::Mat> image;
                    {
                        ScopedTimer timer(logger.timings.decodeMs);
                        image = qrcode::detect::ImageLoader::fromBase64(*base64Items[index], colorModeForDetector(params.type));
                    }

                    if (!image) {
                        SPDLOG_ERROR("[traceId={}] image decode fail", traceId);
                        return qrcode::detect::Result(0u);
                    }

                    std::shared_ptr<qrcode::detect::Detector> detector;
                    {
                        ScopedTimer timer(logger.timings.createDetectorMs);
                        detector = DetectorFactory(params.type, *currentContext, params.maxWindowSize, params.overlapRatio);
                    }

                    if (!detector) {
                        SPDLOG_ERROR("[traceId={}] detector type 非法 {}", traceId, static_cast<int>(params.type));
                        return qrcode::detect::Result(0u);
                    }

                    std::optional<qrcode::detect::Result> result;
                    {
                        ScopedTimer timer(logger.timings.detectMs);
                        result = detector->detect(image, traceId);
                    }

                    if (!result) {
                        return qrcode::detect::Result(0u);
                    }
                    return result.value();
                });
            return SendSuccess(ctx, results);
        } catch (const std::exception &err) {
            SPDLOG_ERROR("[traceId={}] {}", traceId, err.what());
            return SendFail(ctx, 400, err.what());
        }
    } while (0);

    return SendFail(ctx, 400, "base64 and url empty");
}

int Detect::detectFile(const HttpContextPtr &ctx) {
    const auto traceId = getOrCreateTraceId(ctx);
    qrcode::detect::DetectorType type = static_cast<qrcode::detect::DetectorType>(ctx->request->Get<int>("type", 1));
    int maxWindowSize = ctx->request->Get<int>("maxWindowSize", 0);
    float overlapRatio = ctx->request->Get<float>("overlapRatio", 0.2f);
    const auto &form = ctx->request->GetForm();
    auto iter = form.find("file");
    if (iter == form.end() || iter->second.content.empty()) {
        SPDLOG_ERROR("[traceId={}] file empty", traceId);
        return SendFail(ctx, 400, "file empty");
    }
    const std::string &content = iter->second.content;
    TaskTimingLogger logger(traceId, "file", "");

    std::shared_ptr<qrcode::detect::Detector> detector;
    {
        ScopedTimer timer(logger.timings.createDetectorMs);
        detector = DetectorFactory(type, *context::Context::Current(), maxWindowSize, overlapRatio);
    }
    if (!detector) {
        SPDLOG_ERROR("[traceId={}] create detector fial type: {}", traceId, static_cast<int>(type));
        auto msg = fmt::format("create detector fial type: {}", static_cast<int>(type));
        return SendFail(ctx, 400, msg);
    }

    std::shared_ptr<cv::Mat> image;
    {
        ScopedTimer timer(logger.timings.decodeMs);
        image = qrcode::detect::ImageLoader::fromBytes((const unsigned char *)content.data(), content.size(), colorModeForDetector(type));
    }

    std::optional<qrcode::detect::Result> result;
    {
        ScopedTimer timer(logger.timings.detectMs);
        result = detector->detect(image, traceId);
    }
    if (result) {
        return SendSuccess(ctx, result.value());
    }
    return SendSuccess(ctx, qrcode::detect::Result(0));
}
};  // namespace handler
