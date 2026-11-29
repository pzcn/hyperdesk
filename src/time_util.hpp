#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>
#include <cstdint>
#include <immintrin.h>

namespace oss {

inline uint64_t qpc_us() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>((now.QuadPart * 1000000ULL) / freq.QuadPart);
}

class ScopedMmcss {
public:
    explicit ScopedMmcss(const wchar_t* task_name = L"Games") {
        timeBeginPeriod(1);
        DWORD idx = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task_name, &idx);
        if (handle_) {
            AvSetMmThreadPriority(handle_, AVRT_PRIORITY_HIGH);
        }
    }
    ~ScopedMmcss() {
        if (handle_) AvRevertMmThreadCharacteristics(handle_);
        timeEndPeriod(1);
    }
private:
    HANDLE handle_ = nullptr;
};

// Sub-100us precision timer combining Windows 10/11 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION + short spin tail
class HighResTimer {
public:
    HighResTimer() {
        timer_ = CreateWaitableTimerExW(
            nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS);
        if (!timer_) {
            timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }
    }
    ~HighResTimer() {
        if (timer_) CloseHandle(timer_);
    }

    void sleep_until_us(uint64_t target_qpc_us) {
        uint64_t now = qpc_us();
        if (now >= target_qpc_us) return;
        uint64_t remain = target_qpc_us - now;

        // Sleep with kernel high-res waitable timer up to ~350us before deadline
        if (remain > 450 && timer_) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>((remain - 350) * 10); // 100ns units, relative
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer_, 50);
            }
        }
        // Short _mm_pause() spin for final sub-millisecond precision (vital for 144Hz/240Hz pacing)
        while (qpc_us() < target_qpc_us) {
            _mm_pause();
        }
    }

    void sleep_for_us(uint64_t duration_us) {
        sleep_until_us(qpc_us() + duration_us);
    }

private:
    HANDLE timer_ = nullptr;
};

} // namespace oss
