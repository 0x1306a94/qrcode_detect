//
//  url_result_cache.cpp
//  qrcode_detect_server
//

#include "url_result_cache.hpp"

#include "handler/nlohmann_json_reponse_provide.hpp"

#ifndef SPDLOG_ACTIVE_LEVEL
#define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_TRACE
#endif

#include <spdlog/spdlog.h>

#include <hv/json.hpp>
#include <hv/md5.h>

#include <sqlite3.h>

#include <chrono>
#include <filesystem>

namespace fs = std::filesystem;

namespace handler {

namespace {

constexpr std::uint64_t kPruneIntervalWrites = 256;

int64_t currentUnixSeconds() {
    auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
}

}  // namespace

std::string UrlResultCache::BuildKey(const CacheEntryMeta &meta) {
    std::string raw;
    raw.reserve(meta.url.size() + 40);
    raw.append(meta.url);
    raw.push_back('|');
    raw.append(std::to_string(meta.type));
    raw.push_back('|');
    raw.append(std::to_string(meta.maxWindowSize));
    raw.push_back('|');
    raw.append(std::to_string(meta.overlapRatio));
    if (meta.maxWindowSize > 0 && meta.stopOnFirst) {
        raw.append("|1");
    }

    char hex[33] = {0};
    hv_md5_hex(reinterpret_cast<unsigned char *>(raw.data()),
               static_cast<unsigned int>(raw.size()),
               hex,
               sizeof(hex));
    return std::string(hex, 32);
}

UrlResultCache::UrlResultCache(const CacheConfig &config)
    : config_(config) {
    if (config_.memoryCapacity > 0) {
        memoryCache_ = std::make_unique<hv::LRUCache<std::string, MemoryEntry>>(config_.memoryCapacity);
    }

    if (!config_.cacheDir.empty()) {
        if (!initSqlite(config_.cacheDir)) {
            SPDLOG_WARN("SQLite url cache init failed for dir {}, falling back to memory cache only", config_.cacheDir);
        }
    }
}

UrlResultCache::~UrlResultCache() {
    std::lock_guard<std::mutex> lock(dbMutex_);
    closeSqlite();
}

bool UrlResultCache::enabled() const {
    return memoryCache_ != nullptr || db_ != nullptr;
}

bool UrlResultCache::persistent() const {
    return db_ != nullptr;
}

bool UrlResultCache::initSqlite(const std::string &cacheDir) {
    try {
        fs::path dirPath(cacheDir);
        if (!fs::exists(dirPath)) {
            fs::create_directories(dirPath);
        }
    } catch (const std::exception &err) {
        SPDLOG_ERROR("create cache directory failed: {} - {}", cacheDir, err.what());
        return false;
    }

    const std::string dbPath = (fs::path(cacheDir) / "url_cache.db").string();
    std::lock_guard<std::mutex> lock(dbMutex_);

    const int openFlags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    if (sqlite3_open_v2(dbPath.c_str(), &db_, openFlags, nullptr) != SQLITE_OK) {
        SPDLOG_ERROR("sqlite3_open_v2 failed: {} - {}", dbPath, db_ ? sqlite3_errmsg(db_) : "out of memory");
        closeSqlite();
        return false;
    }

    const char *pragmaSql =
        "PRAGMA journal_mode=WAL;"
        "PRAGMA synchronous=NORMAL;"
        "PRAGMA busy_timeout=3000;";

    char *errMsg = nullptr;
    if (sqlite3_exec(db_, pragmaSql, nullptr, nullptr, &errMsg) != SQLITE_OK) {
        SPDLOG_ERROR("sqlite3 pragma setup failed: {}", errMsg ? errMsg : "unknown error");
        sqlite3_free(errMsg);
        closeSqlite();
        return false;
    }

    if (!migrateSchemaLocked()) {
        closeSqlite();
        return false;
    }

    const char *selectSql = "SELECT result_json, expires_at FROM url_cache WHERE cache_key = ?1;";
    const char *upsertSql =
        "INSERT OR REPLACE INTO url_cache(cache_key, url, request_params, result_json, updated_at, expires_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";
    const char *deleteSql = "DELETE FROM url_cache WHERE cache_key = ?1;";

    if (sqlite3_prepare_v2(db_, selectSql, -1, &selectStmt_, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, upsertSql, -1, &upsertStmt_, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, deleteSql, -1, &deleteStmt_, nullptr) != SQLITE_OK) {
        SPDLOG_ERROR("sqlite3_prepare_v2 failed: {}", sqlite3_errmsg(db_));
        closeSqlite();
        return false;
    }

    pruneLocked(currentUnixSeconds(), true);
    return true;
}

bool UrlResultCache::migrateSchemaLocked() {
    sqlite3_stmt *versionStmt = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA user_version;", -1, &versionStmt, nullptr) != SQLITE_OK) {
        SPDLOG_ERROR("sqlite3 query user_version failed: {}", sqlite3_errmsg(db_));
        return false;
    }

    int version = 0;
    if (sqlite3_step(versionStmt) == SQLITE_ROW) {
        version = sqlite3_column_int(versionStmt, 0);
    }
    sqlite3_finalize(versionStmt);

    if (version == kCurrentSchemaVersion) {
        return true;
    }

    if (version > kCurrentSchemaVersion) {
        SPDLOG_WARN("unsupported url_cache schema version {} (supported <= {})", version, kCurrentSchemaVersion);
        return false;
    }

    auto execSql = [this](const char *sql) -> bool {
        char *errMsg = nullptr;
        if (sqlite3_exec(db_, sql, nullptr, nullptr, &errMsg) != SQLITE_OK) {
            SPDLOG_ERROR("sqlite3 migration failed: {}", errMsg ? errMsg : "unknown error");
            sqlite3_free(errMsg);
            return false;
        }
        return true;
    };

    if (!execSql("BEGIN IMMEDIATE;")) {
        return false;
    }

    bool ok = true;
    if (version == 0) {
        const char *schemaV1Sql =
            "DROP TABLE IF EXISTS url_cache;"
            "CREATE TABLE url_cache ("
            "  cache_key      TEXT PRIMARY KEY,"
            "  url            TEXT NOT NULL,"
            "  request_params TEXT NOT NULL,"
            "  result_json    TEXT,"
            "  updated_at     INTEGER NOT NULL,"
            "  expires_at     INTEGER NOT NULL"
            ");"
            "CREATE INDEX idx_url_cache_updated_at ON url_cache(updated_at);"
            "CREATE INDEX idx_url_cache_expires_at ON url_cache(expires_at);";
        ok = execSql(schemaV1Sql);
    }

    if (ok) {
        const std::string setVersionSql = "PRAGMA user_version = " + std::to_string(kCurrentSchemaVersion) + ";";
        ok = execSql(setVersionSql.c_str());
    }

    if (!ok) {
        execSql("ROLLBACK;");
        return false;
    }

    if (!execSql("COMMIT;")) {
        execSql("ROLLBACK;");
        return false;
    }

    return true;
}

void UrlResultCache::closeSqlite() {
    if (selectStmt_ != nullptr) {
        sqlite3_finalize(selectStmt_);
        selectStmt_ = nullptr;
    }
    if (upsertStmt_ != nullptr) {
        sqlite3_finalize(upsertStmt_);
        upsertStmt_ = nullptr;
    }
    if (deleteStmt_ != nullptr) {
        sqlite3_finalize(deleteStmt_);
        deleteStmt_ = nullptr;
    }
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

void UrlResultCache::deleteFromDb(const std::string &key) {
    if (db_ == nullptr || deleteStmt_ == nullptr) {
        return;
    }

    std::lock_guard<std::mutex> lock(dbMutex_);
    sqlite3_reset(deleteStmt_);
    sqlite3_clear_bindings(deleteStmt_);
    sqlite3_bind_text(deleteStmt_, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    sqlite3_step(deleteStmt_);
    sqlite3_reset(deleteStmt_);
}

void UrlResultCache::pruneLocked(int64_t nowSeconds, bool forceCount) {
    if (db_ == nullptr) {
        return;
    }

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM url_cache WHERE expires_at > 0 AND expires_at <= ?1;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, nowSeconds);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    if (config_.diskMaxEntries == 0) {
        return;
    }

    if (!forceCount && estimatedDbRows_ <= config_.diskMaxEntries) {
        return;
    }

    std::size_t totalRows = 0;
    stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM url_cache;", -1, &stmt, nullptr) != SQLITE_OK) {
        return;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        sqlite3_int64 count = sqlite3_column_int64(stmt, 0);
        if (count > 0) {
            totalRows = static_cast<std::size_t>(count);
        }
    }
    sqlite3_finalize(stmt);

    if (totalRows > config_.diskMaxEntries) {
        const std::size_t excess = totalRows - config_.diskMaxEntries;
        const char *trimSql =
            "DELETE FROM url_cache WHERE rowid IN ("
            "  SELECT rowid FROM url_cache ORDER BY updated_at ASC, rowid ASC LIMIT ?1"
            ");";
        stmt = nullptr;
        if (sqlite3_prepare_v2(db_, trimSql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(excess));
            if (sqlite3_step(stmt) == SQLITE_DONE) {
                totalRows = config_.diskMaxEntries;
            }
            sqlite3_finalize(stmt);
        }
    }
    estimatedDbRows_ = totalRows;
}

bool UrlResultCache::get(const std::string &key, qrcode::detect::Result &result) {
    if (!enabled()) {
        return false;
    }

    const int64_t now = currentUnixSeconds();

    if (memoryCache_ != nullptr) {
        MemoryEntry entry;
        if (memoryCache_->get(key, entry)) {
            if (entry.expiresAt == 0 || now < entry.expiresAt) {
                result = std::move(entry.result);
                return true;
            }
            memoryCache_->remove(key);
            deleteFromDb(key);
            return false;
        }
    }

    if (db_ == nullptr || selectStmt_ == nullptr) {
        return false;
    }

    std::string rawJson;
    int64_t expiresAt = 0;
    bool found = false;
    bool isNullResult = false;
    bool expired = false;

    {
        std::lock_guard<std::mutex> lock(dbMutex_);
        sqlite3_reset(selectStmt_);
        sqlite3_clear_bindings(selectStmt_);
        sqlite3_bind_text(selectStmt_, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);

        if (sqlite3_step(selectStmt_) == SQLITE_ROW) {
            expiresAt = sqlite3_column_int64(selectStmt_, 1);
            if (expiresAt > 0 && now >= expiresAt) {
                expired = true;
            } else if (sqlite3_column_type(selectStmt_, 0) == SQLITE_NULL) {
                isNullResult = true;
                found = true;
            } else {
                const unsigned char *text = sqlite3_column_text(selectStmt_, 0);
                const int textLen = sqlite3_column_bytes(selectStmt_, 0);
                if (text != nullptr && textLen > 0) {
                    rawJson.assign(reinterpret_cast<const char *>(text), static_cast<std::size_t>(textLen));
                    found = true;
                }
            }
        }
        sqlite3_reset(selectStmt_);

        if (expired && deleteStmt_ != nullptr) {
            sqlite3_reset(deleteStmt_);
            sqlite3_clear_bindings(deleteStmt_);
            sqlite3_bind_text(deleteStmt_, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
            sqlite3_step(deleteStmt_);
            sqlite3_reset(deleteStmt_);
        }
    }

    if (!found) {
        return false;
    }

    if (isNullResult) {
        qrcode::detect::Result emptyResult{0};
        if (memoryCache_ != nullptr) {
            memoryCache_->put(key, MemoryEntry{emptyResult, expiresAt});
        }
        result = std::move(emptyResult);
        return true;
    }

    try {
        nlohmann::json parsed = nlohmann::json::parse(rawJson);
        qrcode::detect::Result loaded{0};
        ns::from_json(parsed, loaded);
        if (memoryCache_ != nullptr) {
            memoryCache_->put(key, MemoryEntry{loaded, expiresAt});
        }
        result = std::move(loaded);
        return true;
    } catch (const std::exception &err) {
        SPDLOG_WARN("parse cached json failed: {}", err.what());
        deleteFromDb(key);
        return false;
    }
}

void UrlResultCache::put(const std::string &key, const CacheEntryMeta &meta, const qrcode::detect::Result &result) {
    if (!enabled()) {
        return;
    }

    const int64_t now = currentUnixSeconds();
    const int64_t expiresAt = (config_.ttlSeconds > 0) ? (now + config_.ttlSeconds) : 0;

    if (memoryCache_ != nullptr) {
        memoryCache_->put(key, MemoryEntry{result, expiresAt});
    }

    if (db_ == nullptr || upsertStmt_ == nullptr) {
        return;
    }

    const bool isEmptyResult = result.values.empty();
    std::string serializedResult;
    std::string serializedParams;
    try {
        if (!isEmptyResult) {
            nlohmann::json resultJson;
            ns::to_json(resultJson, result);
            serializedResult = resultJson.dump();
        }

        nlohmann::json paramsJson = {
            {"type", meta.type},
            {"maxWindowSize", meta.maxWindowSize},
            {"overlapRatio", meta.overlapRatio},
            {"stopOnFirst", meta.maxWindowSize > 0 && meta.stopOnFirst},
        };
        serializedParams = paramsJson.dump();
    } catch (const std::exception &err) {
        SPDLOG_WARN("serialize cache json failed: {}", err.what());
        return;
    }

    std::lock_guard<std::mutex> lock(dbMutex_);
    sqlite3_reset(upsertStmt_);
    sqlite3_clear_bindings(upsertStmt_);
    sqlite3_bind_text(upsertStmt_, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(upsertStmt_, 2, meta.url.data(), static_cast<int>(meta.url.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(upsertStmt_, 3, serializedParams.data(), static_cast<int>(serializedParams.size()), SQLITE_TRANSIENT);
    if (isEmptyResult) {
        sqlite3_bind_null(upsertStmt_, 4);
    } else {
        sqlite3_bind_text(upsertStmt_, 4, serializedResult.data(), static_cast<int>(serializedResult.size()), SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(upsertStmt_, 5, now);
    sqlite3_bind_int64(upsertStmt_, 6, expiresAt);
    const int rc = sqlite3_step(upsertStmt_);
    sqlite3_reset(upsertStmt_);

    if (rc != SQLITE_DONE) {
        SPDLOG_WARN("sqlite3 upsert failed: {}", sqlite3_errmsg(db_));
        return;
    }

    ++estimatedDbRows_;
    if ((++writeCount_ % kPruneIntervalWrites) == 0) {
        pruneLocked(now);
    }
}

}  // namespace handler
