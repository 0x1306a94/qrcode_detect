//
//  metrics.hpp
//  qrcode_detect_server
//

#ifndef metrics_hpp
#define metrics_hpp

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include <hv/json.hpp>

namespace handler {

struct StageTimings {
    std::optional<uint64_t> createDetectorMs;
    std::optional<uint64_t> cacheLookupMs;
    std::optional<uint64_t> downloadMs;
    std::optional<uint64_t> decodeMs;
    std::optional<uint64_t> detectMs;
    std::optional<uint64_t> cacheSaveMs;
    uint64_t totalMs = 0;
    bool cacheHit = false;
};

class Metrics {
  public:
    static Metrics &instance();

    void observe(const std::string &source, const StageTimings &timings);
    nlohmann::json snapshot() const;

  private:
    struct StageHistogram {
        uint64_t count = 0;
        uint64_t sum = 0;
        uint64_t max = 0;
        uint64_t buckets[11] = {};
        uint64_t overflow = 0;

        void record(uint64_t ms);
        nlohmann::json toJson() const;
    };

    void recordStage(const std::string &source, const std::string &stage, uint64_t ms);

    mutable std::mutex mutex_;
    std::map<std::string, std::map<std::string, StageHistogram>> data_;
};

};  // namespace handler

#endif /* metrics_hpp */
