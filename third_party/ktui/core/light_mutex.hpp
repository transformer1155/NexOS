#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
#include <immintrin.h>
#endif

namespace ktui {

// 零 CRT/libcpmt 依赖的轻量跨平台自旋锁 (彻底避免 Windows MSVC std::mutex 拖入 _Sys_errtab 与 EH4 异常运行时)
class LightMutex {
public:
    constexpr LightMutex() noexcept = default;
    LightMutex(const LightMutex&) = delete;
    LightMutex& operator=(const LightMutex&) = delete;

    void lock() noexcept {
        uint32_t spin = 0;
        while (m_flag.test_and_set(std::memory_order_acquire)) {
#if defined(__cpp_lib_atomic_flag_test)
            while (m_flag.test(std::memory_order_relaxed)) {
                if (spin < 64u) {
                    cpu_relax();
                    ++spin;
                } else {
                    std::this_thread::yield();
                }
            }
#else
            if (spin < 64u) {
                cpu_relax();
                ++spin;
            } else {
                std::this_thread::yield();
            }
#endif
        }
    }

    void unlock() noexcept {
        m_flag.clear(std::memory_order_release);
    }

private:
    static inline void cpu_relax() noexcept {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
        _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
        asm volatile("yield" ::: "memory");
#endif
    }
    std::atomic_flag m_flag = ATOMIC_FLAG_INIT;
};

class LightLock {
public:
    explicit LightLock(LightMutex& m) noexcept : m_mutex(m) { m_mutex.lock(); }
    ~LightLock() noexcept { m_mutex.unlock(); }
    LightLock(const LightLock&) = delete;
    LightLock& operator=(const LightLock&) = delete;

private:
    LightMutex& m_mutex;
};

} // namespace ktui
