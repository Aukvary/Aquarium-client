#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace Aquarium::Common {

template <std::size_t SIZE>
    requires(SIZE > 0)
class CoroutineExecutor {
public:
    using UiFunc = std::function<void()>;
    using UiPoster = std::function<void(UiFunc)>;

    explicit CoroutineExecutor(UiPoster uiPoster)
        : _uiPoster(std::move(uiPoster)) {
        for (auto& worker : _workers) {
            worker =
                std::jthread([this](std::stop_token st) { WorkerLoop(st); });
        }
    }

    ~CoroutineExecutor() {
        Stop();
    }

    CoroutineExecutor(const CoroutineExecutor&) = delete;
    CoroutineExecutor& operator=(const CoroutineExecutor&) = delete;
    CoroutineExecutor(CoroutineExecutor&&) = delete;
    CoroutineExecutor& operator=(CoroutineExecutor&&) = delete;

    void Stop() {
        {
            std::scoped_lock lock(_mutex);

            if (_stopped.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
        }

        for (auto& worker : _workers) {
            worker.request_stop();
        }

        _cv.notify_all();
        _uiSpaceAvailable.notify_all();

        for (auto& worker : _workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }

        _queue.clear();
        for (auto& pending : _uiQueue) {
            pending = PendingHandle{};
        }
    }

    [[nodiscard]]
    bool IsStopped() const noexcept {
        return _stopped.load(std::memory_order_acquire);
    }

    struct BackgroundAwaiter {
        CoroutineExecutor& executor;

        [[nodiscard]]
        bool await_ready() const noexcept {
            return executor.IsStopped();
        }

        [[nodiscard]]
        bool await_suspend(std::coroutine_handle<> handle) const {
            return executor.Enqueue(handle);
        }

        void await_resume() const noexcept {}
    };

    struct UiAwaiter {
        CoroutineExecutor& executor;

        [[nodiscard]]
        bool await_ready() const noexcept {
            return executor.IsStopped();
        }

        [[nodiscard]]
        bool await_suspend(std::coroutine_handle<> handle) const {
            return executor.PostToUi(handle);
        }

        void await_resume() const noexcept {}
    };

    [[nodiscard]]
    BackgroundAwaiter Background() noexcept {
        return BackgroundAwaiter{*this};
    }

    [[nodiscard]]
    UiAwaiter Ui() noexcept {
        return UiAwaiter{*this};
    }

private:
    class PendingHandle {
    private:
        std::coroutine_handle<> _handle;

    public:
        explicit PendingHandle(std::coroutine_handle<> handle = {}) noexcept
            : _handle(handle) {}

        PendingHandle(PendingHandle&& other) noexcept
            : _handle(std::exchange(other._handle, {})) {}

        PendingHandle& operator=(PendingHandle&& other) noexcept {
            if (_handle)
                _handle.destroy();
            _handle = std::exchange(other._handle, {});
            return *this;
        }

        ~PendingHandle() {
            if (_handle) {
                _handle.destroy();
            }
        }

        void Resume() noexcept {
            if (auto handle = std::exchange(_handle, {})) {
                handle.resume();
            }
        }
    };

    UiPoster _uiPoster;
    std::atomic<bool> _stopped{false};
    std::mutex _mutex;
    std::condition_variable_any _cv;
    std::deque<PendingHandle> _queue;
    std::condition_variable _uiSpaceAvailable;
    std::array<PendingHandle, SIZE> _uiQueue;
    std::size_t _uiHead{0};
    std::size_t _uiSize{0};
    std::array<std::jthread, SIZE> _workers;

    bool Enqueue(std::coroutine_handle<> handle) {
        {
            std::scoped_lock lock(_mutex);
            if (_stopped.load(std::memory_order_acquire)) {
                return false;
            }
            _queue.emplace_back(handle);
        }
        _cv.notify_one();
        return true;
    }

    bool PostToUi(std::coroutine_handle<> handle) {
        {
            std::unique_lock lock(_mutex);
            if (!IsStopped() && _uiSize == _uiQueue.size()) {
                lock.unlock();
                _uiPoster([this] { DrainUiQueue(); });
                lock.lock();
                _uiSpaceAvailable.wait(lock, [this] {
                    return IsStopped() || _uiSize < _uiQueue.size();
                });
            }
            if (IsStopped()) {
                return false;
            }
            const auto tail = (_uiHead + _uiSize) % _uiQueue.size();
            _uiQueue[tail] = PendingHandle(handle);
            _uiSize++;
        }

        _uiPoster([this] { DrainUiQueue(); });
        return true;
    }

    void DrainUiQueue() {
        for (;;) {
            PendingHandle pending;
            {
                std::scoped_lock lock(_mutex);
                if (IsStopped() || _uiSize == 0) {
                    return;
                }

                pending = std::move(_uiQueue[_uiHead]);
                _uiHead = (_uiHead + 1) % _uiQueue.size();
                --_uiSize;
            }

            _uiSpaceAvailable.notify_one();
            pending.Resume();
        }
    }

    void WorkerLoop(std::stop_token stopToken) {
        while (!stopToken.stop_requested()) {
            PendingHandle pending;
            {
                std::unique_lock lock(_mutex);
                _cv.wait(lock, stopToken, [this, &stopToken] {
                    return stopToken.stop_requested() ||
                           _stopped.load(std::memory_order_acquire) ||
                           !_queue.empty();
                });

                if (stopToken.stop_requested() ||
                    _stopped.load(std::memory_order_acquire)) {
                    break;
                }

                if (_queue.empty()) {
                    continue;
                }

                pending = std::move(_queue.front());
                _queue.pop_front();
            }

            pending.Resume();
        }
    }
};

} // namespace Aquarium::Common
