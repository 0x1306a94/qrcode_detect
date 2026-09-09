//
//  metrics.cpp
//  qrcode_detect_server
//

#include "metrics.hpp"

namespace handler {

namespace {
constexpr uint64_t kBuckets[] = {5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000, 10000};
constexpr std::size_t kBucketCount = sizeof(kBuckets) / sizeof(kBuckets[0]);
}  // namespace

Metrics &Metrics::instance() {
    static Metrics metrics;
    return metrics;
}

void Metrics::StageHistogram::record(uint64_t ms) {
    count += 1;
    sum += ms;
    if (ms > max) {
        max = ms;
    }
    for (std::size_t index = 0; index < kBucketCount; ++index) {
        if (ms <= kBuckets[index]) {
            buckets[index] += 1;
            return;
        }
    }
    overflow += 1;
}

nlohmann::json Metrics::StageHistogram::toJson() const {
    uint64_t p99 = max;
    if (count > 0) {
        uint64_t target = (count * 99 + 99) / 100;
        if (target < 1) {
            target = 1;
        }
        uint64_t accumulated = 0;
        bool found = false;
        for (std::size_t index = 0; index < kBucketCount; ++index) {
            accumulated += buckets[index];
            if (accumulated >= target) {
                p99 = kBuckets[index];
                found = true;
                break;
            }
        }
        if (!found) {
            p99 = max;
        }
    }

    return nlohmann::json{
        {"count", count},
        {"avg_ms", count == 0 ? 0 : sum / count},
        {"max_ms", max},
        {"p99_ms", p99},
    };
}

void Metrics::recordStage(const std::string &source, const std::string &stage, uint64_t ms) {
    data_[source][stage].record(ms);
}

void Metrics::observe(const std::string &source, const StageTimings &timings) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (timings.createDetectorMs) {
        recordStage(source, "create_detector", *timings.createDetectorMs);
    }
    if (timings.downloadMs) {
        recordStage(source, "download", *timings.downloadMs);
    }
    if (timings.decodeMs) {
        recordStage(source, "decode", *timings.decodeMs);
    }
    if (timings.detectMs) {
        recordStage(source, "detect", *timings.detectMs);
    }
    recordStage(source, "total", timings.totalMs);
}

nlohmann::json Metrics::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json result = nlohmann::json::object();
    for (const auto &sourceEntry : data_) {
        nlohmann::json stages = nlohmann::json::object();
        for (const auto &stageEntry : sourceEntry.second) {
            stages[stageEntry.first] = stageEntry.second.toJson();
        }
        result[sourceEntry.first] = std::move(stages);
    }
    return result;
}

};  // namespace handler
