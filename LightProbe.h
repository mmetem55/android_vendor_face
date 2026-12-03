// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <mutex>
#include <string>
#include <vector>

#include "FaceCamera.h"

namespace x6837::face {

// Screen light response check: a real face reflects the backlight step, a face on a screen does not.
class LightProbe {
  public:
    struct Roi {
        int x = 0, y = 0, w = 0, h = 0;
    };
    struct Result {
        bool ran = false;
        int frames = 0;
        int b0 = 0, b1 = 0, bmax = 0;
        float faceGain = 0;
        float ctxGain = 0;
        float faceR = 0;
        float ctxR = 0;
        int lag = 0;
        float faceBase = 0, ctxBase = 0;
        std::string timeline;
    };

    LightProbe() = default;
    ~LightProbe();

    bool start(FaceCamera* cam);
    void stop();

    bool ready();
    Result evaluate(const Roi& face);

  private:
    struct Rec {
        int64_t tMs;
        float level;
        std::vector<uint8_t> thumb;
    };
    void onFrame(const uint8_t* nv21);
    bool setBacklight(int v);

    FaceCamera* mCam = nullptr;
    std::mutex mLock;
    bool mActive = false;
    bool mAborted = false;
    std::atomic<bool> mStopAe{false};
    std::thread mAeThread;
    bool mAeLocked = false;
    int mB0 = 0, mB1 = 0, mBmax = 0, mLastWritten = 0;
    bool mWrote = false;
    int64_t mT0 = 0;
    std::vector<Rec> mRecs;
};

}  // namespace x6837::face
