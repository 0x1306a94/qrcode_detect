//
//  server_context.cpp
//  qrcode_detect_server
//
//  Created by king on 2024/3/29.
//

#include "server_context.hpp"

#include "handler/ordered_worker_pool.hpp"

#include <qrcode_detect/core/detector.hpp>
#include <qrcode_detect/core/detector_factory.hpp>

#include <algorithm>
#include <thread>

namespace context {
static Context *g_context = nullptr;
Context::Context(const std::string model_dir, const handler::CacheConfig &cache_config, std::size_t detect_worker_count)
    : m_model_dir(model_dir)
    , m_cache_dir(cache_config.cacheDir)
    , m_detect_worker_pool(std::make_unique<handler::OrderedWorkerPool>(detect_worker_count))
    , m_url_result_cache(std::make_unique<handler::UrlResultCache>(cache_config)) {
}

Context::~Context() = default;

Context *Context::Current() {
    return g_context;
}

std::size_t Context::DefaultDetectWorkerCount() {
    int cpu_count = std::thread::hardware_concurrency();
    int base_count = cpu_count == 0 ? 4 : cpu_count;
    auto final_count = std::max(4, std::min(base_count * 2, 8));
    return final_count;
}

std::string Context::GetModelDir() const {
    return m_model_dir;
}

std::string Context::GetCacheDir() const {
    return m_cache_dir;
}

handler::OrderedWorkerPool &Context::GetDetectWorkerPool() const {
    return *m_detect_worker_pool;
}

handler::UrlResultCache &Context::GetUrlResultCache() const {
    return *m_url_result_cache;
}

std::shared_ptr<qrcode::detect::Detector> Context::GetDetector(qrcode::detect::DetectorType type) const {
    if (type < qrcode::detect::DetectorType::Wechat || type > qrcode::detect::DetectorType::ZBar) {
        return nullptr;
    }

    thread_local std::shared_ptr<qrcode::detect::Detector> cache[5];
    auto index = static_cast<int>(type);
    if (!cache[index]) {
        cache[index] = qrcode::detect::DetectorFactory::Create(type, m_model_dir);
    }
    return cache[index];
}

void Context::Init(const std::string model_dir, const handler::CacheConfig &cache_config, std::size_t detect_worker_count) {
    if (detect_worker_count > 1) {
        qrcode::detect::Detector::setNumThreads(1);
    }
    delete g_context;
    g_context = new Context(model_dir, cache_config, detect_worker_count);
}

void Context::Shutdown() {
    delete g_context;
    g_context = nullptr;
}

};  // namespace context
