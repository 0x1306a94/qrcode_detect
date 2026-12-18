//
//  url_result_cache.hpp
//  qrcode_detect_server
//

#ifndef url_result_cache_hpp
#define url_result_cache_hpp

#include <qrcode_detect/core/detect_result.hpp>

#include <hv/LRUCache.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

struct sqlite3;
struct sqlite3_stmt;

namespace handler {

struct CacheConfig {
    std::string cacheDir;
    std::size_t memoryCapacity = 10000;
    std::size_t diskMaxEntries = 1000000;
    int64_t ttlSeconds = 0;
};

struct CacheEntryMeta {
    std::string url;
    int type = 1;
    int maxWindowSize = 0;
    float overlapRatio = 0.2f;
    bool stopOnFirst = false;
};

class UrlResultCache {
  public:
    static constexpr int kCurrentSchemaVersion = 1;

    explicit UrlResultCache(const CacheConfig &config);
    ~UrlResultCache();

    UrlResultCache(const UrlResultCache &) = delete;
    UrlResultCache &operator=(const UrlResultCache &) = delete;

    static std::string BuildKey(const CacheEntryMeta &meta);

    bool enabled() const;
    bool persistent() const;
    bool get(const std::string &key, qrcode::detect::Result &result);
    void put(const std::string &key, const CacheEntryMeta &meta, const qrcode::detect::Result &result);

  private:
    struct MemoryEntry {
        qrcode::detect::Result result{0};
        int64_t expiresAt = 0;
    };

    bool initSqlite(const std::string &cacheDir);
    bool migrateSchemaLocked();
    void closeSqlite();
    void deleteFromDb(const std::string &key);
    void pruneLocked(int64_t nowSeconds, bool forceCount = false);

    CacheConfig config_;
    std::unique_ptr<hv::LRUCache<std::string, MemoryEntry>> memoryCache_;
    std::mutex dbMutex_;
    sqlite3 *db_ = nullptr;
    sqlite3_stmt *selectStmt_ = nullptr;
    sqlite3_stmt *upsertStmt_ = nullptr;
    sqlite3_stmt *deleteStmt_ = nullptr;
    std::uint64_t writeCount_ = 0;
    std::size_t estimatedDbRows_ = 0;
};

}  // namespace handler

#endif /* url_result_cache_hpp */
