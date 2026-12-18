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

#include <qrcode_detect/core/detect_result.hpp>
#include <qrcode_detect/core/detector.hpp>
#include <qrcode_detect/core/image_loader.hpp>
#include <qrcode_detect/core/sliding_window_detector.hpp>

#include <algorithm>
#include <chrono>
#include <atomic>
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
static std::string computeCacheKey(const std::string &url,
                                   int type,
                                   int maxWindowSize,
                                   float overlapRatio,
                                   bool stopOnFirst = false) {
    std::string data = url + "|" + std::to_string(type) + "|" + std::to_string(maxWindowSize) + "|" + std::to_string(overlapRatio);
    if (maxWindowSize > 0 && stopOnFirst) {
        data += "|1";
    }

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

struct PreparedDetectItem {
    std::shared_ptr<cv::Mat> image;
    std::optional<qrcode::detect::Result> immediateResult;
    std::string cacheKey;
    std::unique_ptr<TaskTimingLogger> logger;
};

static std::vector<qrcode::detect::Result> runParallelSlidingWindowDetect(
    std::vector<PreparedDetectItem> &preparedItems,
    const context::Context &currentContext,
    qrcode::detect::DetectorType type,
    int maxWindowSize,
    float overlapRatio,
    bool stopOnFirst,
    const std::string &traceId,
    const std::string &cacheDir,
    bool useCache) {
    struct ImageTaskSlice {
        std::vector<std::size_t> taskIndices;
        bool windowed = false;
    };

    struct FlatWindowTask {
        std::size_t imageIndex = 0;
        std::shared_ptr<cv::Mat> image;
        std::optional<qrcode::detect::Rect> window;
    };

    struct WindowTaskOutcome {
        std::optional<qrcode::detect::Result> result;
        uint64_t createDetectorMs = 0;
        std::chrono::steady_clock::time_point detectStart;
        std::chrono::steady_clock::time_point detectEnd;
        bool detectorValid = false;
        bool skipped = false;
    };

    std::vector<ImageTaskSlice> slices(preparedItems.size());
    std::vector<std::vector<qrcode::detect::Rect>> perImageWindows(preparedItems.size());
    std::vector<std::size_t> perImageTaskCounts(preparedItems.size(), 0);
    std::size_t maxTasksPerImage = 0;
    std::size_t totalTasks = 0;

    for (std::size_t imageIndex = 0; imageIndex < preparedItems.size(); ++imageIndex) {
        const auto &item = preparedItems[imageIndex];
        if (!item.image) {
            continue;
        }

        auto windows = qrcode::detect::SlidingWindowDetector::CalculateWindows(item.image, maxWindowSize, overlapRatio);
        if (!windows.empty()) {
            slices[imageIndex].windowed = true;
            perImageTaskCounts[imageIndex] = windows.size();
            perImageWindows[imageIndex] = std::move(windows);
        } else {
            slices[imageIndex].windowed = false;
            perImageTaskCounts[imageIndex] = 1;
        }
        slices[imageIndex].taskIndices.reserve(perImageTaskCounts[imageIndex]);
        maxTasksPerImage = std::max(maxTasksPerImage, perImageTaskCounts[imageIndex]);
        totalTasks += perImageTaskCounts[imageIndex];
    }

    std::vector<FlatWindowTask> windowTasks;
    windowTasks.reserve(totalTasks);
    for (std::size_t windowIndex = 0; windowIndex < maxTasksPerImage; ++windowIndex) {
        for (std::size_t imageIndex = 0; imageIndex < preparedItems.size(); ++imageIndex) {
            if (windowIndex >= perImageTaskCounts[imageIndex]) {
                continue;
            }
            const auto &item = preparedItems[imageIndex];
            slices[imageIndex].taskIndices.push_back(windowTasks.size());
            if (slices[imageIndex].windowed) {
                windowTasks.push_back(FlatWindowTask{imageIndex, item.image, perImageWindows[imageIndex][windowIndex]});
            } else {
                windowTasks.push_back(FlatWindowTask{imageIndex, item.image, std::nullopt});
            }
        }
    }

    auto imageFound = std::make_unique<std::atomic<bool>[]>(preparedItems.size());
    for (std::size_t i = 0; i < preparedItems.size(); ++i) {
        imageFound[i].store(false, std::memory_order_relaxed);
    }

    std::vector<WindowTaskOutcome> taskOutcomes;
    if (!windowTasks.empty()) {
        taskOutcomes = currentContext.GetDetectWorkerPool().run(
            windowTasks.size(),
            [&](std::size_t taskIndex) {
                WindowTaskOutcome outcome;
                const auto &task = windowTasks[taskIndex];

                if (stopOnFirst && task.window.has_value() &&
                    imageFound[task.imageIndex].load(std::memory_order_relaxed)) {
                    outcome.detectorValid = true;
                    outcome.skipped = true;
                    return outcome;
                }

                std::shared_ptr<qrcode::detect::Detector> detector;
                {
                    spdlog::stopwatch sw;
                    detector = currentContext.GetDetector(type);
                    outcome.createDetectorMs = duration_cast<milliseconds>(sw.elapsed()).count();
                }

                if (!detector) {
                    SPDLOG_ERROR("[traceId={}] detector type 非法 {}", traceId, static_cast<int>(type));
                    return outcome;
                }

                outcome.detectorValid = true;
                outcome.detectStart = std::chrono::steady_clock::now();
                if (task.window.has_value()) {
                    outcome.result = qrcode::detect::SlidingWindowDetector::DetectWindow(*detector, task.image, *task.window, traceId);
                    if (stopOnFirst && outcome.result.has_value() && !outcome.result->values.empty()) {
                        imageFound[task.imageIndex].store(true, std::memory_order_relaxed);
                    }
                } else {
                    outcome.result = detector->detect(task.image, traceId);
                }
                outcome.detectEnd = std::chrono::steady_clock::now();
                return outcome;
            });
    }

    std::vector<qrcode::detect::Result> results;
    results.reserve(preparedItems.size());

    for (std::size_t imageIndex = 0; imageIndex < preparedItems.size(); ++imageIndex) {
        auto &item = preparedItems[imageIndex];
        const auto &slice = slices[imageIndex];
        if (slice.taskIndices.empty()) {
            results.push_back(item.immediateResult.has_value() ? std::move(*item.immediateResult) : qrcode::detect::Result(0u));
            item.logger.reset();
            continue;
        }

        bool allDetectorsValid = true;
        uint64_t maxCreateDetectorMs = 0;
        auto minDetectStart = std::chrono::steady_clock::time_point::max();
        auto maxDetectEnd = std::chrono::steady_clock::time_point::min();

        for (std::size_t taskIndex : slice.taskIndices) {
            const auto &outcome = taskOutcomes[taskIndex];
            if (outcome.skipped) {
                continue;
            }
            maxCreateDetectorMs = std::max(maxCreateDetectorMs, outcome.createDetectorMs);
            if (!outcome.detectorValid) {
                allDetectorsValid = false;
                continue;
            }
            minDetectStart = std::min(minDetectStart, outcome.detectStart);
            maxDetectEnd = std::max(maxDetectEnd, outcome.detectEnd);
        }

        if (item.logger) {
            item.logger->timings.createDetectorMs = maxCreateDetectorMs;
        }

        if (!allDetectorsValid) {
            results.emplace_back(0u);
            item.logger.reset();
            continue;
        }

        std::optional<qrcode::detect::Result> finalResult;
        uint64_t mergeMs = 0;
        if (slice.windowed) {
            spdlog::stopwatch mergeSw;
            std::vector<qrcode::detect::Result> windowResults;
            windowResults.reserve(slice.taskIndices.size());
            for (std::size_t taskIndex : slice.taskIndices) {
                auto &outcome = taskOutcomes[taskIndex];
                if (outcome.result.has_value()) {
                    windowResults.push_back(std::move(*outcome.result));
                }
            }
            finalResult = qrcode::detect::SlidingWindowDetector::MergeResults(std::move(windowResults));
            mergeMs = duration_cast<milliseconds>(mergeSw.elapsed()).count();
        } else {
            finalResult = std::move(taskOutcomes[slice.taskIndices.front()].result);
        }

        if (item.logger) {
            uint64_t spanMs = (minDetectStart <= maxDetectEnd)
                                  ? static_cast<uint64_t>(duration_cast<milliseconds>(maxDetectEnd - minDetectStart).count())
                                  : 0;
            item.logger->timings.detectMs = spanMs + mergeMs;
        }

        if (!finalResult.has_value()) {
            results.emplace_back(0u);
            item.logger.reset();
            continue;
        }

        if (useCache) {
            if (item.logger) {
                ScopedTimer timer(item.logger->timings.cacheSaveMs);
                saveCache(cacheDir, item.cacheKey, traceId, *finalResult);
            } else {
                saveCache(cacheDir, item.cacheKey, traceId, *finalResult);
            }
        }

        results.push_back(std::move(*finalResult));
        item.logger.reset();
    }

    return results;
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
            if (params.maxWindowSize > 0) {
                auto preparedItems = currentContext->GetDetectWorkerPool().run(
                    params.url.size(),
                    [&](std::size_t index) {
                        const auto &url = params.url[index];
                        if (!(url.find("http://") == 0 || url.find("https://") == 0)) {
                            SPDLOG_ERROR("[traceId={}] url 非法 {}", traceId, url);
                            return PreparedDetectItem{nullptr, qrcode::detect::Result(0u), {}, nullptr};
                        }

                        auto logger = std::make_unique<TaskTimingLogger>(traceId, "url", url);

                        std::string cacheKey;
                        if (useCache) {
                            qrcode::detect::Result cachedResult{0};
                            bool hit = false;
                            {
                                ScopedTimer timer(logger->timings.cacheLookupMs);
                                cacheKey = computeCacheKey(url, static_cast<int>(params.type), params.maxWindowSize, params.overlapRatio, params.stopOnFirst);
                                hit = loadCache(cacheDir, cacheKey, traceId, cachedResult);
                            }
                            if (hit) {
                                logger->timings.cacheHit = true;
                                return PreparedDetectItem{nullptr, std::move(cachedResult), {}, nullptr};
                            }
                        }

                        std::string body;
                        std::size_t size = 0;
                        {
                            ScopedTimer timer(logger->timings.downloadMs);
                            size = qrcode::download::image_from_url(url, body);
                        }

                        if (size == 0) {
                            SPDLOG_WARN("[traceId={}] download failed or empty: {}", traceId, url);
                            return PreparedDetectItem{nullptr, qrcode::detect::Result(0u), {}, nullptr};
                        }

                        std::shared_ptr<cv::Mat> image;
                        {
                            ScopedTimer timer(logger->timings.decodeMs);
                            image = qrcode::detect::ImageLoader::fromBytes(
                                reinterpret_cast<const unsigned char *>(body.data()),
                                body.size(),
                                colorModeForDetector(params.type));
                        }

                        if (!image) {
                            SPDLOG_ERROR("[traceId={}] image decode fail", traceId);
                            return PreparedDetectItem{nullptr, qrcode::detect::Result(0u), {}, nullptr};
                        }

                        return PreparedDetectItem{std::move(image), std::nullopt, std::move(cacheKey), std::move(logger)};
                    });

                auto results = runParallelSlidingWindowDetect(
                    preparedItems,
                    *currentContext,
                    params.type,
                    params.maxWindowSize,
                    params.overlapRatio,
                    params.stopOnFirst,
                    traceId,
                    cacheDir,
                    useCache);
                return SendSuccess(ctx, results);
            }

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

                    std::string body;
                    std::size_t size = 0;
                    {
                        ScopedTimer timer(logger.timings.downloadMs);
                        size = qrcode::download::image_from_url(url, body);
                    }

                    if (size == 0) {
                        SPDLOG_WARN("[traceId={}] download failed or empty: {}", traceId, url);
                        return qrcode::detect::Result(0u);
                    }

                    std::shared_ptr<cv::Mat> image;
                    {
                        ScopedTimer timer(logger.timings.decodeMs);
                        image = qrcode::detect::ImageLoader::fromBytes(
                            reinterpret_cast<const unsigned char *>(body.data()),
                            body.size(),
                            colorModeForDetector(params.type));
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
            if (params.maxWindowSize > 0) {
                auto preparedItems = currentContext->GetDetectWorkerPool().run(
                    base64Items.size(),
                    [&](std::size_t index) {
                        auto logger = std::make_unique<TaskTimingLogger>(traceId, "base64", std::to_string(index));

                        std::shared_ptr<cv::Mat> image;
                        {
                            ScopedTimer timer(logger->timings.decodeMs);
                            image = qrcode::detect::ImageLoader::fromBase64(*base64Items[index], colorModeForDetector(params.type));
                        }

                        if (!image) {
                            SPDLOG_ERROR("[traceId={}] image decode fail", traceId);
                            return PreparedDetectItem{nullptr, qrcode::detect::Result(0u), {}, nullptr};
                        }

                        return PreparedDetectItem{std::move(image), std::nullopt, {}, std::move(logger)};
                    });

                auto results = runParallelSlidingWindowDetect(
                    preparedItems,
                    *currentContext,
                    params.type,
                    params.maxWindowSize,
                    params.overlapRatio,
                    params.stopOnFirst,
                    traceId,
                    "",
                    false);
                return SendSuccess(ctx, results);
            }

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
    bool stopOnFirst = ctx->request->Get<bool>("stopOnFirst", false);
    const auto &form = ctx->request->GetForm();
    auto iter = form.find("file");
    if (iter == form.end() || iter->second.content.empty()) {
        SPDLOG_ERROR("[traceId={}] file empty", traceId);
        return SendFail(ctx, 400, "file empty");
    }

    auto currentContext = context::Context::Current();
    if (!currentContext) {
        SPDLOG_ERROR("[traceId={}] context not initialized", traceId);
        return SendFail(ctx, 500, "context not initialized");
    }

    if (type < qrcode::detect::DetectorType::Wechat || type > qrcode::detect::DetectorType::ZBar) {
        SPDLOG_ERROR("[traceId={}] create detector fial type: {}", traceId, static_cast<int>(type));
        auto msg = fmt::format("create detector fial type: {}", static_cast<int>(type));
        return SendFail(ctx, 400, msg);
    }

    if (maxWindowSize > 0) {
        const std::string &content = iter->second.content;
        TaskTimingLogger logger(traceId, "file", "");

        std::shared_ptr<cv::Mat> image;
        {
            ScopedTimer timer(logger.timings.decodeMs);
            image = qrcode::detect::ImageLoader::fromBytes((const unsigned char *)content.data(), content.size(), colorModeForDetector(type));
        }

        auto windows = qrcode::detect::SlidingWindowDetector::CalculateWindows(image, maxWindowSize, overlapRatio);
        if (!windows.empty()) {
            struct FileWindowOutcome {
                std::optional<qrcode::detect::Result> result;
                uint64_t createDetectorMs = 0;
            };

            try {
                std::optional<qrcode::detect::Result> result;
                uint64_t maxCreateDetectorMs = 0;
                {
                    ScopedTimer timer(logger.timings.detectMs);
                    std::atomic<bool> found(false);
                    auto windowOutcomes = currentContext->GetDetectWorkerPool().run(
                        windows.size(),
                        [&](std::size_t index) {
                            FileWindowOutcome outcome;
                            if (stopOnFirst && found.load(std::memory_order_relaxed)) {
                                return outcome;
                            }
                            std::shared_ptr<qrcode::detect::Detector> detector;
                            {
                                spdlog::stopwatch sw;
                                detector = currentContext->GetDetector(type);
                                outcome.createDetectorMs = duration_cast<milliseconds>(sw.elapsed()).count();
                            }
                            if (!detector) {
                                return outcome;
                            }
                            outcome.result = qrcode::detect::SlidingWindowDetector::DetectWindow(*detector, image, windows[index], traceId);
                            if (stopOnFirst && outcome.result.has_value() && !outcome.result->values.empty()) {
                                found.store(true, std::memory_order_relaxed);
                            }
                            return outcome;
                        });

                    std::vector<qrcode::detect::Result> windowResults;
                    windowResults.reserve(windowOutcomes.size());
                    for (auto &outcome : windowOutcomes) {
                        maxCreateDetectorMs = std::max(maxCreateDetectorMs, outcome.createDetectorMs);
                        if (outcome.result.has_value()) {
                            windowResults.push_back(std::move(*outcome.result));
                        }
                    }
                    result = qrcode::detect::SlidingWindowDetector::MergeResults(std::move(windowResults));
                }
                logger.timings.createDetectorMs = maxCreateDetectorMs;

                if (result) {
                    return SendSuccess(ctx, result.value());
                }
                return SendSuccess(ctx, qrcode::detect::Result(0));
            } catch (const std::exception &err) {
                SPDLOG_ERROR("[traceId={}] {}", traceId, err.what());
                return SendFail(ctx, 400, err.what());
            }
        }

        std::shared_ptr<qrcode::detect::Detector> detector;
        {
            ScopedTimer timer(logger.timings.createDetectorMs);
            detector = currentContext->GetDetector(type);
        }
        if (!detector) {
            SPDLOG_ERROR("[traceId={}] create detector fial type: {}", traceId, static_cast<int>(type));
            auto msg = fmt::format("create detector fial type: {}", static_cast<int>(type));
            return SendFail(ctx, 400, msg);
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

    auto fileContent = std::make_shared<std::string>(std::move(ctx->request->form["file"].content));
    try {
        currentContext->GetDetectWorkerPool().submit(
            [ctx, currentContext, traceId, type, fileContent]() {
                try {
                    TaskTimingLogger logger(traceId, "file", "");

                    std::shared_ptr<cv::Mat> image;
                    {
                        ScopedTimer timer(logger.timings.decodeMs);
                        image = qrcode::detect::ImageLoader::fromBytes(
                            reinterpret_cast<const unsigned char *>(fileContent->data()),
                            fileContent->size(),
                            colorModeForDetector(type));
                    }

                    std::shared_ptr<qrcode::detect::Detector> detector;
                    {
                        ScopedTimer timer(logger.timings.createDetectorMs);
                        detector = DetectorFactory(type, *currentContext);
                    }
                    if (!detector) {
                        SPDLOG_ERROR("[traceId={}] create detector fial type: {}", traceId, static_cast<int>(type));
                        auto msg = fmt::format("create detector fial type: {}", static_cast<int>(type));
                        SendFail(ctx, 400, msg);
                        return;
                    }

                    std::optional<qrcode::detect::Result> result;
                    {
                        ScopedTimer timer(logger.timings.detectMs);
                        result = detector->detect(image, traceId);
                    }
                    SendSuccess(ctx, result ? result.value() : qrcode::detect::Result(0));
                } catch (const std::exception &err) {
                    SPDLOG_ERROR("[traceId={}] {}", traceId, err.what());
                    SendFail(ctx, 500, err.what());
                } catch (...) {
                    SPDLOG_ERROR("[traceId={}] unknown error", traceId);
                    SendFail(ctx, 500, "unknown error");
                }
            });
    } catch (const std::exception &err) {
        SPDLOG_ERROR("[traceId={}] {}", traceId, err.what());
        return SendFail(ctx, 500, err.what());
    }
    return HTTP_STATUS_UNFINISHED;
}
};  // namespace handler
