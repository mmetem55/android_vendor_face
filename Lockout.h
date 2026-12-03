// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>

namespace x6837::face {

// Failed attempt counter: 5 failures lock for 30 s, 20 failures lock until a credential reset.
class Lockout {
  public:
    enum class State { NONE, TIMED, PERMANENT };

    State state(int64_t* remainingMs);
    void onFailure();
    void onSuccess();
    void reset();

  private:
    static constexpr int kTimedAfter = 5;
    static constexpr int kPermanentAfter = 20;
    static constexpr int64_t kTimedMs = 30000;

    std::mutex mLock;
    int mFailures = 0;
    std::chrono::steady_clock::time_point mUntil{};
};

}  // namespace x6837::face
