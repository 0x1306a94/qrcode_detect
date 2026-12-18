//
//  AutoBuffer.cpp
//  qrcode_detect_server
//
//  Created by king on 2024/3/29.
//

#include <qrcode_detect/core/AutoBuffer.hpp>

#include <algorithm>
#include <limits>

namespace qrcode {
namespace common {
AutoBuffer::AutoBuffer(size_t malloc_unitsize)
    : m_malloc_unitsize(malloc_unitsize > 0 ? malloc_unitsize : 1)
    , m_capacity(0)
    , m_size(0) {
}

AutoBuffer::~AutoBuffer() {
    Reset();
}

AutoBuffer::AutoBuffer(AutoBuffer &&other) noexcept {
    if (m_ptr != nullptr) {
        free(m_ptr);
        m_ptr = nullptr;
    }

    m_ptr = other.m_ptr;
    m_size = other.m_size;
    m_malloc_unitsize = other.m_malloc_unitsize;
    m_capacity = other.m_capacity;

    other.m_ptr = nullptr;
    other.m_size = 0;
    other.m_capacity = 0;
}

AutoBuffer &AutoBuffer::operator=(AutoBuffer &&other) {
    if (this == &other) {
        return *this;
    }

    if (m_ptr != nullptr) {
        free(m_ptr);
        m_ptr = nullptr;
    }

    m_ptr = other.m_ptr;
    m_size = other.m_size;
    m_malloc_unitsize = other.m_malloc_unitsize;
    m_capacity = other.m_capacity;

    other.m_ptr = nullptr;
    other.m_size = 0;
    other.m_capacity = 0;

    return *this;
}

void AutoBuffer::Reserve(size_t capacity) {
    grow(capacity);
}

void AutoBuffer::Append(const char *data, size_t size) {
    if (data == nullptr || size == 0) {
        return;
    }
    size_t new_capacity = m_size + size;
    grow(new_capacity);
    if (m_ptr == nullptr || m_capacity < new_capacity) {
        return;
    }
    memcpy(m_ptr + m_size, data, size);
    m_size += size;
}

void AutoBuffer::Reset() {
    if (m_ptr != nullptr) {
        free(m_ptr);
        m_ptr = nullptr;
        m_size = 0;
        m_capacity = 0;
    }
}

const char *AutoBuffer::data() const {
    return m_ptr;
}

const size_t AutoBuffer::size() const {
    return m_size;
}

void AutoBuffer::grow(size_t capacity) {
    size_t old_capacity = m_capacity;
    if (capacity > old_capacity) {
        size_t target_capacity = capacity;
        if (old_capacity > 0 && old_capacity <= std::numeric_limits<size_t>::max() / 2) {
            target_capacity = std::max(target_capacity, old_capacity * 2);
        }
        size_t remainder = target_capacity % m_malloc_unitsize;
        size_t final_capacity = target_capacity;
        if (remainder != 0) {
            size_t pad = m_malloc_unitsize - remainder;
            final_capacity = (target_capacity <= std::numeric_limits<size_t>::max() - pad) ? (target_capacity + pad) : target_capacity;
        }
        char *new_ptr = (char *)realloc(m_ptr, final_capacity);
        if (new_ptr == NULL) {
            free(m_ptr);
            m_ptr = nullptr;
            m_size = 0;
            m_capacity = 0;
            return;
        }
        m_ptr = new_ptr;
        m_capacity = final_capacity;
    }
}
};  // namespace common
};  // namespace qrcode
