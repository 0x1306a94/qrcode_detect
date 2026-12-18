#include "url_result_cache.hpp"

#include <hv/json.hpp>
#include <sqlite3.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << std::endl;
        std::exit(1);
    }
}

struct TempDirGuard {
    fs::path path;

    explicit TempDirGuard(const std::string &suffix) {
        auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("qrcode_detect_cache_test_" + suffix + "_" + std::to_string(ts));
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

qrcode::detect::Result makeResult(uint64_t elapsed, const std::string &content, int x, int y, int w, int h) {
    std::vector<qrcode::detect::Value> values;
    if (!content.empty()) {
        values.emplace_back(content, qrcode::detect::Rect(x, y, w, h));
    }
    return qrcode::detect::Result(elapsed, std::move(values));
}

handler::CacheEntryMeta makeMeta(const std::string &url,
                                 int type = 1,
                                 int maxWindowSize = 0,
                                 float overlapRatio = 0.2f,
                                 bool stopOnFirst = false) {
    return handler::CacheEntryMeta{url, type, maxWindowSize, overlapRatio, stopOnFirst};
}

bool isLowerHex32(const std::string &value) {
    if (value.size() != 32) {
        return false;
    }
    for (unsigned char ch : value) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return false;
        }
    }
    return true;
}

void testBuildKey() {
    auto k1 = handler::UrlResultCache::BuildKey(makeMeta("https://example.com/a.jpg", 1, 0, 0.2f, false));
    auto k2 = handler::UrlResultCache::BuildKey(makeMeta("https://example.com/a.jpg", 1, 0, 0.2f, true));
    require(isLowerHex32(k1), "BuildKey must return 32-char lowercase MD5 hex");
    require(k1 == k2, "stopOnFirst must not change key when maxWindowSize <= 0");

    auto k3 = handler::UrlResultCache::BuildKey(makeMeta("https://example.com/a.jpg", 1, 600, 0.2f, false));
    auto k4 = handler::UrlResultCache::BuildKey(makeMeta("https://example.com/a.jpg", 1, 600, 0.2f, true));
    require(isLowerHex32(k3) && isLowerHex32(k4), "windowed keys must be 32-char lowercase MD5 hex");
    require(k3 != k4, "stopOnFirst must isolate key when maxWindowSize > 0");
    require(k1 != k3, "maxWindowSize must isolate key");
}

void testMemoryOnlyAndDisabled() {
    handler::CacheConfig disabledCfg;
    disabledCfg.memoryCapacity = 0;
    handler::UrlResultCache disabledCache(disabledCfg);
    require(!disabledCache.enabled(), "cache with memory=0 and empty dir should be disabled");
    require(!disabledCache.persistent(), "disabled cache should not be persistent");
    disabledCache.put("k1", makeMeta("https://example.com/1.jpg"), makeResult(10, "v1", 1, 2, 3, 4));
    qrcode::detect::Result out{0};
    require(!disabledCache.get("k1", out), "disabled cache should never hit");

    handler::CacheConfig memCfg;
    memCfg.memoryCapacity = 3;
    memCfg.ttlSeconds = 60;
    handler::UrlResultCache memCache(memCfg);
    require(memCache.enabled(), "memory-only cache should be enabled");
    require(!memCache.persistent(), "memory-only cache should not be persistent");

    memCache.put("k1", makeMeta("https://example.com/1.jpg"), makeResult(11, "v1", 10, 20, 30, 40));
    memCache.put("k2", makeMeta("https://example.com/2.jpg"), makeResult(12, "", 0, 0, 0, 0));
    memCache.put("k3", makeMeta("https://example.com/3.jpg"), makeResult(13, "v3", 1, 2, 3, 4));

    require(memCache.get("k2", out), "empty QR result should hit in memory cache");
    require(out.elapsed == 12 && out.values.empty(), "empty QR result fields must match");

    require(memCache.get("k1", out), "k1 should hit");
    require(out.values.size() == 1 && out.values[0].content == "v1", "k1 content must match");

    memCache.put("k4", makeMeta("https://example.com/4.jpg"), makeResult(14, "v4", 5, 6, 7, 8));
    require(!memCache.get("k3", out), "k3 should be evicted from 3-slot LRU");
    require(memCache.get("k1", out), "k1 should remain in LRU");
    require(memCache.get("k2", out), "k2 should remain in LRU");
    require(memCache.get("k4", out), "k4 should remain in LRU");
}

void testSqlitePersistenceSchemaAndPrune() {
    TempDirGuard dir("persist");
    handler::CacheConfig cfg;
    require(cfg.ttlSeconds == 0, "default ttlSeconds should be 0 (never expire)");
    cfg.cacheDir = dir.path.string();
    cfg.memoryCapacity = 2;
    cfg.diskMaxEntries = 4;

    auto m1 = makeMeta("https://example.com/1.jpg?sig=abc", 1, 600, 0.25f, true);
    auto m2 = makeMeta("https://example.com/2.jpg", 1, 0, 0.2f, false);
    auto m3 = makeMeta("https://example.com/3.jpg", 2, 1280, 0.2f, false);
    auto k1 = handler::UrlResultCache::BuildKey(m1);
    auto k2 = handler::UrlResultCache::BuildKey(m2);
    auto k3 = handler::UrlResultCache::BuildKey(m3);

    {
        handler::UrlResultCache cache(cfg);
        require(cache.enabled(), "sqlite cache should be enabled");
        require(cache.persistent(), "sqlite cache should be persistent");
        require(fs::exists(dir.path / "url_cache.db"), "url_cache.db should be created");

        cache.put(k1, m1, makeResult(21, "qr-1", 11, 22, 33, 44));
        cache.put(k2, m2, makeResult(22, "", 0, 0, 0, 0));
        cache.put(k3, m3, makeResult(23, "qr-3", 55, 66, 77, 88));

        // Verify raw SQLite user_version, url, and request_params columns.
        sqlite3 *db = nullptr;
        require(sqlite3_open((dir.path / "url_cache.db").string().c_str(), &db) == SQLITE_OK, "open db for inspection");
        sqlite3_stmt *stmt = nullptr;
        require(sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &stmt, nullptr) == SQLITE_OK, "prepare user_version");
        require(sqlite3_step(stmt) == SQLITE_ROW, "step user_version");
        require(sqlite3_column_int(stmt, 0) == handler::UrlResultCache::kCurrentSchemaVersion, "user_version must be 1");
        sqlite3_finalize(stmt);

        stmt = nullptr;
        require(sqlite3_prepare_v2(db, "SELECT url, request_params, expires_at FROM url_cache WHERE cache_key = ?1;", -1, &stmt, nullptr) == SQLITE_OK,
                "prepare inspect row");
        sqlite3_bind_text(stmt, 1, k1.data(), static_cast<int>(k1.size()), SQLITE_TRANSIENT);
        require(sqlite3_step(stmt) == SQLITE_ROW, "k1 row must exist");
        std::string storedUrl(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
        std::string storedParams(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1)));
        int64_t storedExpiresAt = sqlite3_column_int64(stmt, 2);
        sqlite3_finalize(stmt);

        stmt = nullptr;
        require(sqlite3_prepare_v2(db, "SELECT result_json FROM url_cache WHERE cache_key = ?1;", -1, &stmt, nullptr) == SQLITE_OK,
                "prepare inspect empty row");
        sqlite3_bind_text(stmt, 1, k2.data(), static_cast<int>(k2.size()), SQLITE_TRANSIENT);
        require(sqlite3_step(stmt) == SQLITE_ROW, "k2 row must exist");
        require(sqlite3_column_type(stmt, 0) == SQLITE_NULL, "empty result must store NULL in result_json");
        sqlite3_finalize(stmt);
        sqlite3_close(db);

        require(storedExpiresAt == 0, "default expires_at must be 0 (never expire)");
        require(storedUrl == m1.url, "stored url column must match");
        auto parsedParams = nlohmann::json::parse(storedParams);
        require(parsedParams.at("type").get<int>() == 1, "stored params type must match");
        require(parsedParams.at("maxWindowSize").get<int>() == 600, "stored params maxWindowSize must match");
        require(parsedParams.at("stopOnFirst").get<bool>() == true, "stored params stopOnFirst must match");

        // k1 was evicted from 2-slot memory LRU, must still hit from SQLite and backfill memory.
        qrcode::detect::Result out{0};
        require(cache.get(k1, out), "k1 should hit from SQLite after memory LRU eviction");
        require(out.elapsed == 21 && out.values.size() == 1, "k1 values should match");
        require(out.values[0].content == "qr-1", "k1 content should match");
        require(out.values[0].rect.x == 11 && out.values[0].rect.y == 22 &&
                    out.values[0].rect.width == 33 && out.values[0].rect.height == 44,
                "k1 rect should match");

        // Touch k1 (already in memory) & verify empty k2 also hits from SQLite NULL after eviction.
        auto m4 = makeMeta("https://example.com/4.jpg");
        auto m5 = makeMeta("https://example.com/5.jpg");
        auto m6 = makeMeta("https://example.com/6.jpg");
        cache.put(handler::UrlResultCache::BuildKey(m4), m4, makeResult(24, "qr-4", 1, 2, 3, 4));
        require(cache.get(k2, out), "empty k2 should hit from SQLite NULL after memory LRU eviction");
        require(out.elapsed == 0 && out.values.empty(), "empty k2 loaded from SQLite NULL must have empty values");
        cache.put(handler::UrlResultCache::BuildKey(m5), m5, makeResult(25, "qr-5", 2, 3, 4, 5));
        cache.put(handler::UrlResultCache::BuildKey(m6), m6, makeResult(26, "", 0, 0, 0, 0));
    }

    // Reopen simulates server restart: startup prune keeps newest 4 (k3, k4, k5, k6).
    {
        handler::UrlResultCache reopened(cfg);
        require(reopened.persistent(), "reopened cache should be persistent");
        qrcode::detect::Result out{0};

        require(!reopened.get(k1, out), "k1 should be pruned by diskMaxEntries on reopen");
        require(!reopened.get(k2, out), "k2 should be pruned by diskMaxEntries on reopen");
        require(reopened.get(k3, out), "k3 should survive restart");
        require(out.elapsed == 23 && out.values.size() == 1 && out.values[0].content == "qr-3",
                "k3 payload should survive restart");
        auto k6 = handler::UrlResultCache::BuildKey(makeMeta("https://example.com/6.jpg"));
        require(reopened.get(k6, out), "empty k6 should survive restart via SQLite NULL");
        require(out.elapsed == 0 && out.values.empty(), "empty k6 payload should be empty after restart");
    }

    // Verify periodic prune every 256 writes keeps row count bounded during steady state.
    {
        handler::UrlResultCache cache(cfg);
        std::string firstKey;
        std::string lastKey;
        for (int i = 0; i < 260; ++i) {
            auto meta = makeMeta("https://example.com/bulk_" + std::to_string(i) + ".jpg");
            auto key = handler::UrlResultCache::BuildKey(meta);
            if (i == 0) {
                firstKey = key;
            }
            lastKey = key;
            cache.put(key, meta, makeResult(static_cast<uint64_t>(i), "v_" + std::to_string(i), 0, 0, 10, 10));
        }
        qrcode::detect::Result out{0};
        require(!cache.get(firstKey, out), "bulk_0 should be pruned after periodic prune");
        require(cache.get(lastKey, out), "bulk_259 should remain after periodic prune");
        require(out.values.size() == 1 && out.values[0].content == "v_259", "bulk_259 content should match");
    }
}

void testSchemaMigrationAndVersionGuard() {
    // 1. Legacy v0 table without url/request_params columns is recreated cleanly and bumped to v1.
    {
        TempDirGuard dir("migrate_v0");
        fs::create_directories(dir.path);
        const std::string dbPath = (dir.path / "url_cache.db").string();

        sqlite3 *db = nullptr;
        require(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK, "create legacy v0 db");
        const char *legacySql =
            "CREATE TABLE url_cache (cache_key TEXT PRIMARY KEY, result_json TEXT NOT NULL, updated_at INTEGER NOT NULL, expires_at INTEGER NOT NULL);"
            "INSERT INTO url_cache VALUES ('old_key', '{\"elapsed\":1,\"values\":[]}', 1, 0);";
        require(sqlite3_exec(db, legacySql, nullptr, nullptr, nullptr) == SQLITE_OK, "populate legacy v0 db");
        sqlite3_close(db);

        handler::CacheConfig cfg;
        cfg.cacheDir = dir.path.string();
        cfg.memoryCapacity = 8;
        handler::UrlResultCache cache(cfg);
        require(cache.persistent(), "v0 db should migrate to v1 and remain persistent");

        qrcode::detect::Result out{0};
        require(!cache.get("old_key", out), "legacy v0 rows should be dropped on rebuild");

        auto meta = makeMeta("https://example.com/migrated.jpg");
        auto key = handler::UrlResultCache::BuildKey(meta);
        cache.put(key, meta, makeResult(9, "after-v1", 1, 2, 3, 4));
        require(cache.get(key, out) && out.values.size() == 1 && out.values[0].content == "after-v1",
                "migrated v1 cache should store and read entries");
    }

    // 2. Future schema version (> current) falls back safely to memory-only without touching DB.
    {
        TempDirGuard dir("future_version");
        fs::create_directories(dir.path);
        const std::string dbPath = (dir.path / "url_cache.db").string();

        sqlite3 *db = nullptr;
        require(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK, "create future version db");
        require(sqlite3_exec(db, "PRAGMA user_version = 99;", nullptr, nullptr, nullptr) == SQLITE_OK, "set future version");
        sqlite3_close(db);

        handler::CacheConfig cfg;
        cfg.cacheDir = dir.path.string();
        cfg.memoryCapacity = 8;
        handler::UrlResultCache cache(cfg);
        require(cache.enabled(), "future version fallback should keep memory cache enabled");
        require(!cache.persistent(), "future version db must disable sqlite persistence");

        auto meta = makeMeta("https://example.com/memonly.jpg");
        auto key = handler::UrlResultCache::BuildKey(meta);
        cache.put(key, meta, makeResult(3, "mem-ok", 0, 0, 5, 5));
        qrcode::detect::Result out{0};
        require(cache.get(key, out) && out.values.size() == 1 && out.values[0].content == "mem-ok",
                "memory fallback should still serve hits");
    }
}

void testTtlExpiration() {
    TempDirGuard dir("ttl");
    handler::CacheConfig cfg;
    cfg.cacheDir = dir.path.string();
    cfg.memoryCapacity = 16;
    cfg.diskMaxEntries = 100;
    cfg.ttlSeconds = 1;

    auto m1 = makeMeta("https://example.com/ephemeral.jpg");
    auto k1 = handler::UrlResultCache::BuildKey(m1);
    {
        handler::UrlResultCache cache(cfg);
        cache.put(k1, m1, makeResult(5, "soon-gone", 1, 1, 10, 10));
        qrcode::detect::Result out{0};
        require(cache.get(k1, out), "fresh entry should hit immediately");
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        require(!cache.get(k1, out), "expired entry should miss in memory and db");
    }

    auto m2 = makeMeta("https://example.com/ephemeral_disk.jpg");
    auto k2 = handler::UrlResultCache::BuildKey(m2);
    {
        handler::UrlResultCache cache(cfg);
        cache.put(k2, m2, makeResult(6, "disk-gone", 1, 1, 10, 10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    {
        handler::UrlResultCache reopened(cfg);
        qrcode::detect::Result out{0};
        require(!reopened.get(k2, out), "expired entry should miss after reopen");
    }
}

void testConcurrentAccess() {
    TempDirGuard dir("concurrent");
    handler::CacheConfig cfg;
    cfg.cacheDir = dir.path.string();
    cfg.memoryCapacity = 32;
    cfg.diskMaxEntries = 128;
    cfg.ttlSeconds = 60;

    handler::UrlResultCache cache(cfg);
    constexpr int kThreads = 8;
    constexpr int kIterations = 300;
    std::atomic<int> failures{0};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kIterations; ++i) {
                int id = (t * 17 + i) % 64;
                auto meta = makeMeta("https://example.com/img_" + std::to_string(id) + ".jpg");
                std::string key = handler::UrlResultCache::BuildKey(meta);
                std::string expected = "qr_" + std::to_string(id);
                if ((i % 2) == 0) {
                    cache.put(key, meta, makeResult(static_cast<uint64_t>(id), expected, id, id, 100, 100));
                } else {
                    qrcode::detect::Result out{0};
                    if (cache.get(key, out)) {
                        if (out.values.size() != 1 || out.values[0].content != expected) {
                            failures.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });
    }

    for (auto &th : threads) {
        th.join();
    }
    require(failures.load() == 0, "concurrent get/put must return consistent payloads");
}

}  // namespace

int main() {
    testBuildKey();
    testMemoryOnlyAndDisabled();
    testSqlitePersistenceSchemaAndPrune();
    testSchemaMigrationAndVersionGuard();
    testTtlExpiration();
    testConcurrentAccess();
    std::cout << "url_result_cache_test passed" << std::endl;
    return 0;
}
