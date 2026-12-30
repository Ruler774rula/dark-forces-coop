#pragma once
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

namespace df {
template<class T>
class ThreadQueue {
public:
    explicit ThreadQueue(std::size_t capacity = 4096) : capacity_(capacity) {}
    bool push(T item) {
        std::scoped_lock lock(mutex_);
        if (queue_.size() == capacity_) return false;
        queue_.push_back(std::move(item));
        return true;
    }
    std::deque<T> drain() {
        std::deque<T> result;
        std::scoped_lock lock(mutex_);
        result.swap(queue_);
        return result;
    }
private:
    const std::size_t capacity_;
    std::mutex mutex_;
    std::deque<T> queue_;
};
} // namespace df
