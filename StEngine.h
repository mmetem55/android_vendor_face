// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <mutex>
#include <string>

namespace x6837::face {

struct Frame {
    const uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
};

enum class EnrollKind { STEP, DONE, ACQUIRED, ERROR };

struct EnrollOutcome {
    EnrollKind kind = EnrollKind::ERROR;
    int raw = 0;
    int hidlAcquired = 1;
};

enum class VerifyKind { MATCH, NO_FACE, NOT_MATCHED, ERROR };

// Interface to the SenseTime matcher (libstfaceunlockppl).
class StEngine {
  public:
    static StEngine& get();

    bool initLicense();

    bool open(const std::string& storeDir);
    std::string version();

    bool beginEnroll();
    EnrollOutcome enrollFrame(const Frame& f);

    VerifyKind verifyFrame(const Frame& f, bool requireAttention);

    bool deleteAll();

    static constexpr int kEnrollImages = 5;

  private:
    StEngine() = default;
    bool ensureLicense();

    std::mutex mLock;
    bool mLicensed = false;
    std::string mStoreDir;
};

}  // namespace x6837::face
