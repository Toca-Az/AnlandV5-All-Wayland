#ifndef WAYLAND_CORE_UTIL_RAII_IPC_HPP
#define WAYLAND_CORE_UTIL_RAII_IPC_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <errno.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <type_traits>
#include <unistd.h>

namespace wc {

class UniqueFd {
public:
    explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    ~UniqueFd() noexcept {
        reset();
    }

    [[nodiscard]] int get() const noexcept {
        return fd_;
    }

    [[nodiscard]] bool valid() const noexcept {
        return fd_ >= 0;
    }

    explicit operator bool() const noexcept {
        return valid();
    }

    [[nodiscard]] int release() noexcept {
        const int tmp = fd_;
        fd_ = -1;
        return tmp;
    }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

    [[nodiscard]] UniqueFd dup_cloexec() const noexcept {
        if (fd_ < 0) {
            return UniqueFd{};
        }
        return UniqueFd{::fcntl(fd_, F_DUPFD_CLOEXEC, 0)};
    }

    [[nodiscard]] static bool configure_fd(int fd, bool nonblock) noexcept {
        if (fd < 0) {
            return false;
        }
        const int fd_flags = ::fcntl(fd, F_GETFD, 0);
        if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) {
            return false;
        }
        if (nonblock) {
            const int fl_flags = ::fcntl(fd, F_GETFL, 0);
            if (fl_flags < 0 || ::fcntl(fd, F_SETFL, fl_flags | O_NONBLOCK) < 0) {
                return false;
            }
        }
        return true;
    }

private:
    int fd_;
};

template <typename T, size_t Capacity>
class SpscRing {
    static_assert(Capacity >= 2U && (Capacity & (Capacity - 1U)) == 0U,
                  "SpscRing Capacity must be a power of two >= 2");
    static_assert(std::is_trivially_copyable_v<T>,
                  "SpscRing element type must be trivially copyable");

public:
    SpscRing() noexcept = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    [[nodiscard]] bool push(const T& item) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1U) & kMask;
        if (next == tail_.load(std::memory_order_acquire)) {
            return false;
        }
        buffer_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool pop(T& out) noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        out = buffer_[tail];
        tail_.store((tail + 1U) & kMask, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) ==
               tail_.load(std::memory_order_acquire);
    }

    /* 仅限消费者线程或已停止运行后调用 */
    void clear() noexcept {
        tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    static constexpr size_t kMask = Capacity - 1U;

    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
    std::array<T, Capacity> buffer_{};
};

class WakeupEventFd {
public:
    WakeupEventFd() noexcept = default;
    WakeupEventFd(const WakeupEventFd&) = delete;
    WakeupEventFd& operator=(const WakeupEventFd&) = delete;

    [[nodiscard]] bool init() noexcept {
        const int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (efd < 0) {
            return false;
        }
        fd_.reset(efd);
        armed_.store(false, std::memory_order_release);
        return true;
    }

    void close() noexcept {
        fd_.reset();
        armed_.store(false, std::memory_order_release);
    }

    [[nodiscard]] int fd() const noexcept {
        return fd_.get();
    }

    /* 合并唤醒：使用 seq_cst 保证先写入队列后置位 armed_，避免唤醒丢失 */
    void notify() noexcept {
        if (!fd_.valid()) {
            return;
        }
        if (!armed_.exchange(true, std::memory_order_seq_cst)) {
            const uint64_t one = 1U;
            for (;;) {
                const ssize_t n = ::write(fd_.get(), &one, sizeof(one));
                if (n == static_cast<ssize_t>(sizeof(one))) {
                    break;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
        }
    }

    /* 必须在消费者排空 SpscRing 之前调用：先清除 armed_ 再排空内核计数器 */
    [[nodiscard]] bool drain() noexcept {
        if (!fd_.valid()) {
            return false;
        }
        armed_.store(false, std::memory_order_seq_cst);
        bool drained_any = false;
        uint64_t val = 0;
        for (;;) {
            const ssize_t n = ::read(fd_.get(), &val, sizeof(val));
            if (n == static_cast<ssize_t>(sizeof(val))) {
                drained_any = true;
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        return drained_any;
    }

private:
    UniqueFd fd_{};
    std::atomic<bool> armed_{false};
};

}  // namespace wc

#endif  // WAYLAND_CORE_UTIL_RAII_IPC_HPP
