// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "LightProbe.h"
#include "pad/Pad.h"

namespace x6837::face {

// Presentation-attack policy: liveness and second recognizer checks on the matcher result.
class Antispoof {
  public:
    enum class Mode { OFF, LOG, ENFORCE };

    struct Sample {
        bool face = false;
        float live = -1.f;
        float luma = 0.f;
        float embCos = -2.f;
        pad::FaceBox box;
        LightProbe::Roi raw;
        std::vector<float> emb;
    };

    struct Verdict {
        bool pass = true;
        std::string reason;
    };

    static Antispoof& get();

    Mode mode();
    bool usable();
    bool hasEmbedder();

    Sample analyze(const uint8_t* nv21, int w, int h, int level,
                   const std::vector<std::vector<float>>* enrolled = nullptr);

    Verdict decide(std::vector<Sample>& confirm, const std::vector<std::vector<float>>& enrolled);

    Verdict decideLight(const LightProbe::Result& r, float faceBoxW);

    void logLight(const LightProbe::Result& r);

    Verdict decideEnrollment(const std::vector<Sample>& steps, std::vector<std::vector<float>>* keep);

  private:
    Antispoof() = default;
    bool ensureLoaded();
    float prop(const char* name, float def);

    std::mutex mLock;
    bool mTried = false;
    bool mOk = false;
    pad::Pad mPad;
};

}  // namespace x6837::face
