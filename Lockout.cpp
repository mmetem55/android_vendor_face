// SPDX-License-Identifier: Apache-2.0
#include "Lockout.h"

namespace x6837::face {

using Clock = std::chrono::steady_clock;

Lockout::State Lockout::state(int64_t* remainingMs) {
    std::lock_guard<std::mutex> g(mLock);
    if (remainingMs) *remainingMs = 0;
    if (mFailures >= kPermanentAfter) return State::PERMANENT;
    auto now = Clock::now();
    if (mFailures >= kTimedAfter && now < mUntil) {
        if (remainingMs) {
            *remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(mUntil - now).count();
        }
        return State::TIMED;
    }
    return State::NONE;
}

void Lockout::onFailure() {
    std::lock_guard<std::mutex> g(mLock);
    mFailures++;
    if (mFailures >= kTimedAfter && mFailures < kPermanentAfter &&
        (mFailures - kTimedAfter) % kTimedAfter == 0) {
        mUntil = Clock::now() + std::chrono::milliseconds(kTimedMs);
    }
}

void Lockout::onSuccess() { reset(); }

void Lockout::reset() {
    std::lock_guard<std::mutex> g(mLock);
    mFailures = 0;
    mUntil = Clock::time_point{};
}

}  // namespace x6837::face
