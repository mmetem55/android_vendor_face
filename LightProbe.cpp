/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "FaceHal.Light"

#include "LightProbe.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace x6837::face {

namespace {
constexpr const char* kBrightness = "/sys/devices/platform/soc/soc:mtk_leds/leds/lcd-backlight/brightness";
constexpr const char* kMaxBrightness = "/sys/devices/platform/soc/soc:mtk_leds/leds/lcd-backlight/max_brightness";

constexpr int kAeLockMs = 350;
constexpr int kRampStartMs = 450;
constexpr int kRampUpMs = 1000;
constexpr int kHoldMs = 200;
constexpr int kRampDownMs = 700;
constexpr int kThumbW = 80, kThumbH = 60, kBlock = 8;
constexpr size_t kMaxRecs = 200;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

bool readInt(const char* path, int* out) {
    std::string s;
    if (!android::base::ReadFileToString(path, &s)) return false;
    *out = atoi(android::base::Trim(s).c_str());
    return true;
}

float smoothstep(float x) {
    x = std::min(1.f, std::max(0.f, x));
    return x * x * (3.f - 2.f * x);
}

double pearson(const std::vector<double>& a, const std::vector<double>& b) {
    const size_t n = a.size();
    if (n < 4) return 0;
    double ma = 0, mb = 0;
    for (size_t i = 0; i < n; i++) { ma += a[i]; mb += b[i]; }
    ma /= n; mb /= n;
    double sab = 0, saa = 0, sbb = 0;
    for (size_t i = 0; i < n; i++) {
        sab += (a[i] - ma) * (b[i] - mb);
        saa += (a[i] - ma) * (a[i] - ma);
        sbb += (b[i] - mb) * (b[i] - mb);
    }
    return saa > 1e-9 && sbb > 1e-9 ? sab / std::sqrt(saa * sbb) : 0;
}
}  // namespace

bool LightProbe::setBacklight(int v) {
    mLastWritten = v;
    mWrote = true;
    return android::base::WriteStringToFile(std::to_string(v), kBrightness);
}

bool LightProbe::start(FaceCamera* cam) {
    int b0 = 0, bmax = 0;
    if (!readInt(kBrightness, &b0) || !readInt(kMaxBrightness, &bmax) || b0 <= 0 || bmax <= 0) return false;
    int b1 = std::min(bmax, std::max(b0 * 3, b0 + bmax / 4));
    if (b1 <= b0 + bmax / 20) return false;
    std::lock_guard<std::mutex> g(mLock);
    mCam = cam;
    mB0 = b0;
    mB1 = b1;
    mBmax = bmax;
    mLastWritten = b0;
    mWrote = false;
    mT0 = nowMs();
    mRecs.clear();
    mAborted = false;
    mActive = true;
    mStopAe = false;
    mAeThread = std::thread([this, cam] {
        auto sleepUntil = [&](int ms) {
            while (!mStopAe && nowMs() - mT0 < ms) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        };
        sleepUntil(kAeLockMs);
        if (mStopAe) return;
        bool locked = cam->setAeLock(true);
        {
            std::lock_guard<std::mutex> g(mLock);
            mAeLocked = locked;
        }
        sleepUntil(kRampStartMs + kRampUpMs + kHoldMs + kRampDownMs + 100);
        if (locked) cam->setAeLock(false);
        std::lock_guard<std::mutex> g(mLock);
        mAeLocked = false;
    });
    cam->setFrameTap([this](const uint8_t* f) { onFrame(f); });
    return true;
}

void LightProbe::onFrame(const uint8_t* nv21) {
    std::lock_guard<std::mutex> g(mLock);
    if (!mActive) return;
    const int64_t t = nowMs() - mT0;

    int cur = 0;
    const bool curOk = !mAborted && readInt(kBrightness, &cur);
    if (curOk && !mWrote && std::abs(cur - mLastWritten) > std::max(8, mB1 / 100)) {
        mB0 = cur;
        mLastWritten = cur;
        mB1 = std::min(mBmax, std::max(mB0 * 3, mB0 + mBmax / 4));
        if (mB1 <= mB0 + mBmax / 20) {
            mAborted = true;
            mActive = false;
            LOG(INFO) << "brightness already near maximum, probe skipped";
            return;
        }
    } else if (curOk && mWrote && std::abs(cur - mLastWritten) > std::max(8, mB1 / 100)) {
        mAborted = true;
        mActive = false;
        LOG(INFO) << "brightness changed by someone else, probe stands down";
        return;
    }
    float level = 0;
    if (t >= kRampStartMs) {
        const int64_t u = t - kRampStartMs;
        if (u < kRampUpMs) level = smoothstep((float)u / kRampUpMs);
        else if (u < kRampUpMs + kHoldMs) level = 1.f;
        else if (u < kRampUpMs + kHoldMs + kRampDownMs)
            level = 1.f - smoothstep((float)(u - kRampUpMs - kHoldMs) / kRampDownMs);
        else level = 0.f;
        setBacklight(mB0 + (int)std::lround((mB1 - mB0) * level));
    }
    if (t > kRampStartMs + kRampUpMs + kHoldMs + kRampDownMs + 100) {
        setBacklight(mB0);
        mActive = false;
        return;
    }
    if (mRecs.size() >= kMaxRecs) return;
    Rec r;
    r.tMs = t;
    r.level = level;
    r.thumb.resize((size_t)kThumbW * kThumbH);
    const int W = FaceCamera::kWidth;
    for (int by = 0; by < kThumbH; by++)
        for (int bx = 0; bx < kThumbW; bx++) {
            int s = 0;
            for (int y = 0; y < kBlock; y += 2)
                for (int x = 0; x < kBlock; x += 2) s += nv21[(size_t)(by * kBlock + y) * W + bx * kBlock + x];
            r.thumb[(size_t)by * kThumbW + bx] = (uint8_t)(s / 16);
        }
    mRecs.push_back(std::move(r));
}

bool LightProbe::ready() {
    std::lock_guard<std::mutex> g(mLock);
    if (mAborted) return true;
    return nowMs() - mT0 >= kRampStartMs + kRampUpMs + kHoldMs + 160 || !mActive;
}

LightProbe::Result LightProbe::evaluate(const Roi& face) {
    Result r;
    std::lock_guard<std::mutex> g(mLock);
    r.b0 = mB0;
    r.b1 = mB1;
    r.bmax = mBmax;
    if (mAborted || mRecs.size() < 12 || face.w <= 0) {
        LOG(INFO) << "probe: no data (aborted=" << mAborted << " recs=" << mRecs.size() << " faceW=" << face.w << ")";
        return r;
    }
    auto mean = [&](const Rec& rec, bool inFace) {
        double s = 0;
        long n = 0;
        const int fx0 = face.x / kBlock, fy0 = face.y / kBlock, fx1 = (face.x + face.w) / kBlock,
                  fy1 = (face.y + face.h) / kBlock;
        for (int y = 2; y < kThumbH - 2; y++)
            for (int x = 2; x < kThumbW - 2; x++) {
                const bool in = x >= fx0 && x < fx1 && y >= fy0 && y < fy1;
                const bool near = x >= fx0 - 3 && x < fx1 + 3 && y >= fy0 - 3 && y < fy1 + 3;
                if (inFace ? in : !near) {
                    s += rec.thumb[(size_t)y * kThumbW + x];
                    n++;
                }
            }
        return n ? s / n : 0.0;
    };
    std::vector<double> F, C, L;
    std::vector<int64_t> T;
    for (const Rec& rec : mRecs) {
        F.push_back(mean(rec, true));
        C.push_back(mean(rec, false));
        L.push_back(rec.level);
        T.push_back(rec.tMs);
    }
    double fb = 0, cb = 0, ft = 0, ct = 0;
    int nb = 0, nt = 0;
    for (size_t i = 0; i < F.size(); i++) {
        if (T[i] >= 150 && T[i] < kRampStartMs + 60) { fb += F[i]; cb += C[i]; nb++; }
        if (T[i] >= kRampStartMs + kRampUpMs - 200 && T[i] < kRampStartMs + kRampUpMs + kHoldMs + 150) { ft += F[i]; ct += C[i]; nt++; }
    }
    if (nb < 2 || nt < 1) {
        LOG(INFO) << "probe: too few frames in the windows (base=" << nb << " top=" << nt << " total=" << F.size() << " lastT=" << (T.empty() ? 0 : T.back()) << ")";
        return r;
    }
    fb /= nb; cb /= nb; ft /= nt; ct /= nt;
    if (fb < 1 || cb < 1) return r;
    r.faceBase = (float)fb; r.ctxBase = (float)cb;
    r.faceGain = (float)(ft / fb - 1.0);
    r.ctxGain = (float)(ct / cb - 1.0);
    int bestLag = 0;
    double bestR = -2;
    double bestC = 0;
    for (int lag = 0; lag <= 4; lag++) {
        std::vector<double> a, b, c;
        for (size_t i = lag; i < F.size(); i++) {
            if (T[i] < 150 || T[i] > kRampStartMs + kRampUpMs + kHoldMs + 150) continue;
            a.push_back(L[i - lag]);
            b.push_back(F[i]);
            c.push_back(C[i]);
        }
        double rf = pearson(a, b);
        if (rf > bestR) { bestR = rf; bestLag = lag; bestC = pearson(a, c); }
    }
    for (size_t i = 0; i < F.size(); i++)
        r.timeline += std::to_string((int)T[i]) + ":" + std::to_string((int)(L[i] * 100)) + ":" + std::to_string((int)F[i]) + ":" + std::to_string((int)C[i]) + ";";
    r.faceR = (float)bestR;
    r.ctxR = (float)bestC;
    r.lag = bestLag;
    r.frames = (int)F.size();
    r.ran = true;
    return r;
}

void LightProbe::stop() {
    FaceCamera* cam = nullptr;
    {
        std::lock_guard<std::mutex> g(mLock);
        cam = mCam;
    }
    if (!cam) return;
    cam->setFrameTap(nullptr);
    mStopAe = true;
    if (mAeThread.joinable()) mAeThread.join();
    std::lock_guard<std::mutex> g(mLock);
    if (mActive && !mAborted) {
        int cur = 0;
        if (readInt(kBrightness, &cur) && cur != mB0) {
            for (int i = 1; i <= 8; i++) {
                setBacklight(cur + (int)std::lround((mB0 - cur) * smoothstep(i / 8.f)));
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
        }
        setBacklight(mB0);
    }
    if (mAeLocked) cam->setAeLock(false);
    mAeLocked = false;
    mActive = false;
    mCam = nullptr;
}

LightProbe::~LightProbe() { stop(); }

}  // namespace x6837::face
