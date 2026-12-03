/* SPDX-License-Identifier: Apache-2.0 */
#define LOG_TAG "FaceHal.Pad"

#include "Antispoof.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <string.h>

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstdlib>

namespace x6837::face {

namespace {
constexpr const char* kModelDir = "/vendor/etc/face/models";
constexpr int kBgrMax = 640 * 480 * 3;
constexpr const char* kCalibFile = "/data/vendor_de/0/facedata/pad_calib.csv";
constexpr off_t kCalibMax = 3 << 20;

void calibRow(const std::string& row) {
    if (!android::base::GetBoolProperty("persist.vendor.face.pad_calib", false)) return;
    struct stat st;
    if (stat(kCalibFile, &st) == 0 && st.st_size > kCalibMax) unlink(kCalibFile);
    FILE* f = fopen(kCalibFile, "a");
    if (!f) return;
    fchmod(fileno(f), 0600);
    fprintf(f, "%lld,%s,%s\n", (long long)time(nullptr), android::base::GetProperty("persist.vendor.face.pad_label", "unlabeled").c_str(), row.c_str());
    fclose(f);
}
}  // namespace

Antispoof& Antispoof::get() {
    static Antispoof a;
    return a;
}

Antispoof::Mode Antispoof::mode() {
    std::string m = android::base::GetProperty("persist.vendor.face.pad", "enforce");
    if (m == "off") return Mode::OFF;
    if (m == "log") return Mode::LOG;
    return Mode::ENFORCE;
}

float Antispoof::prop(const char* name, float def) {
    std::string s = android::base::GetProperty(name, "");
    if (s.empty()) return def;
    char* end = nullptr;
    float v = strtof(s.c_str(), &end);
    return end && *end == '\0' ? v : def;
}

bool Antispoof::ensureLoaded() {
    std::lock_guard<std::mutex> g(mLock);
    if (mTried) return mOk;
    mTried = true;
    std::string err;
    std::string dir = kModelDir;
    std::string over = android::base::GetProperty("persist.vendor.face.pad_models", "");
    if (over.rfind("/mnt/vendor/face_ram/", 0) == 0 && over.find("..") == std::string::npos) dir = over;
    mOk = mPad.init(dir, &err);
    if (!mOk && dir != kModelDir) {
        LOG(WARNING) << "models not found in " << dir << ", using " << kModelDir;
        err.clear();
        mOk = mPad.init(kModelDir, &err);
    }
    if (!mOk) LOG(ERROR) << "presentation-attack models unavailable: " << err;
    else LOG(INFO) << "presentation-attack layer ready (second recognizer: " << (mPad.hasEmbedder() ? "yes" : "no") << ")";
    return mOk;
}

bool Antispoof::usable() { return mode() == Mode::OFF ? false : ensureLoaded(); }

bool Antispoof::hasEmbedder() { return ensureLoaded() && mPad.hasEmbedder(); }

namespace {
void rotateBgr(const std::vector<uint8_t>& src, int w, int h, int quarterTurnsCw, std::vector<uint8_t>* dst,
               int* ow, int* oh) {
    quarterTurnsCw &= 3;
    if (quarterTurnsCw == 0) {
        *dst = src;
        *ow = w;
        *oh = h;
        return;
    }
    const bool swap = quarterTurnsCw & 1;
    *ow = swap ? h : w;
    *oh = swap ? w : h;
    dst->resize(src.size());
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int nx, ny;
            if (quarterTurnsCw == 1) { nx = h - 1 - y; ny = x; }
            else if (quarterTurnsCw == 2) { nx = w - 1 - x; ny = h - 1 - y; }
            else { nx = y; ny = w - 1 - x; }
            memcpy(&(*dst)[((size_t)ny * *ow + nx) * 3], &src[((size_t)y * w + x) * 3], 3);
        }
}
}  // namespace

Antispoof::Sample Antispoof::analyze(const uint8_t* nv21, int w, int h, int level,
                                     const std::vector<std::vector<float>>* enrolled) {
    Sample s;
    if (!ensureLoaded() || (size_t)w * h * 3 > (size_t)kBgrMax) return s;
    std::vector<uint8_t> raw((size_t)w * h * 3), bgr;
    pad::nv21ToBgr(nv21, w, h, raw.data());
    int rw = w, rh = h;
    rotateBgr(raw, w, h, (int)prop("persist.vendor.face.pad_rot", 3.f), &bgr, &rw, &rh);
    if (!raw.empty()) memset_explicit(raw.data(), 0, raw.size());
    s.box = mPad.detect(bgr.data(), rw, rh);
    s.face = s.box.valid;
    if (s.face) {
        const int rot = (int)prop("persist.vendor.face.pad_rot", 3.f) & 3;
        auto toRaw = [&](float nx, float ny, float* x, float* y) {
            if (rot == 1) { *x = ny; *y = h - 1 - nx; }
            else if (rot == 2) { *x = w - 1 - nx; *y = h - 1 - ny; }
            else if (rot == 3) { *x = w - 1 - ny; *y = nx; }
            else { *x = nx; *y = ny; }
        };
        float ax, ay, bx, by;
        toRaw(s.box.x, s.box.y, &ax, &ay);
        toRaw(s.box.x + s.box.w, s.box.y + s.box.h, &bx, &by);
        s.raw.x = (int)std::min(ax, bx);
        s.raw.y = (int)std::min(ay, by);
        s.raw.w = (int)std::fabs(bx - ax);
        s.raw.h = (int)std::fabs(by - ay);
    }
    if (s.face && level >= 1) {
        s.live = mPad.liveness(bgr.data(), rw, rh, s.box);
        if (level >= 2 && mPad.hasEmbedder() && mPad.embed(bgr.data(), rw, rh, s.box, &s.emb) && enrolled) {
            for (const auto& e : *enrolled) s.embCos = std::max(s.embCos, pad::Pad::cosine(s.emb, e));
        }
    }
    if (s.face) {
        double sum = 0;
        int n = 0;
        for (int y = (int)s.box.y; y < (int)(s.box.y + s.box.h) && y < rh; y += 4)
            for (int x = (int)s.box.x; x < (int)(s.box.x + s.box.w) && x < rw; x += 4) {
                if (x < 0 || y < 0) continue;
                const uint8_t* q = &bgr[((size_t)y * rw + x) * 3];
                sum += (q[0] + 2 * q[1] + q[2]) * 0.25;
                n++;
            }
        s.luma = n ? (float)(sum / n) : 0.f;
    }
    calibRow("F," + std::to_string(level) + "," + std::to_string(s.face) + "," + std::to_string(s.live) + "," +
             std::to_string((int)s.box.w) + "x" + std::to_string((int)s.box.h) + "," + std::to_string((int)s.luma) +
             "," + std::to_string(s.embCos));
    if (!bgr.empty()) memset_explicit(bgr.data(), 0, bgr.size());
    if (android::base::GetBoolProperty("persist.vendor.face.pad_debug", false)) {
        LOG(INFO) << "sample L" << level << " face=" << s.face << " live=" << s.live << " cos=" << s.embCos
                  << " box=" << (int)s.box.w << "x" << (int)s.box.h << " conf=" << (int)s.box.conf;
    }
    return s;
}

Antispoof::Verdict Antispoof::decide(std::vector<Sample>& confirm,
                                     const std::vector<std::vector<float>>& enrolled) {
    Verdict v;
    const float liveMin = prop("persist.vendor.face.pad_live_min", 0.30f);
    const float embMin = prop("persist.vendor.face.pad_emb_min", 0.28f);
    const bool dbg = android::base::GetBoolProperty("persist.vendor.face.pad_debug", false);

    auto fail = [&](const std::string& why) {
        if (v.pass) v.reason = why;
        v.pass = false;
    };

    int withFace = 0;
    float liveSum = 0, liveMinSeen = 2.f;
    for (const Sample& s : confirm) {
        if (!s.face || s.live < 0) continue;
        withFace++;
        liveSum += s.live;
        liveMinSeen = std::min(liveMinSeen, s.live);
    }
    if (withFace == 0) {
        fail("no face found by the presentation-attack detector on the matching frames");
        return v;
    }
    const float liveMean = liveSum / withFace;

    if (liveMean < liveMin) fail("liveness " + std::to_string(liveMean) + " < " + std::to_string(liveMin));
    if (liveMinSeen < 0.15f) fail("one matching frame looks like a spoof (" + std::to_string(liveMinSeen) + ")");

    float bestCos = -2.f;
    if (!enrolled.empty() && mPad.hasEmbedder()) {
        for (Sample& s : confirm) {
            if (s.emb.empty()) continue;
            for (const auto& e : enrolled) bestCos = std::max(bestCos, pad::Pad::cosine(s.emb, e));
        }
        if (bestCos < -1.5f) fail("second recognizer produced no embedding");
        else if (bestCos < embMin) fail("second recognizer disagrees (cos " + std::to_string(bestCos) + ")");
    }
    for (Sample& s : confirm) s.embCos = bestCos;
    calibRow("D," + std::to_string(v.pass) + "," + std::to_string(liveMean) + "," + std::to_string(bestCos));

    LOG(INFO) << "decision " << (v.pass ? "PASS" : "REJECT") << " live=" << liveMean << " (min " << liveMinSeen
              << ") cos=" << bestCos << (v.pass ? "" : " why: " + v.reason) << (dbg ? " [debug]" : "");
    return v;
}

namespace {
float displayNits(float norm) {
    static const float bl[] = {0.0f, 0.035433073f, 0.05511811f, 0.114173226f, 0.17322835f, 0.23228346f, 0.2913386f,
                               0.3503937f, 0.40944883f, 0.46850392f, 0.52755904f, 0.5866142f, 0.6456693f,
                               0.70472443f, 0.7637795f, 0.8228347f, 0.88188976f, 0.9409449f, 1.0f};
    static const float nt[] = {4.f, 22.f, 30.f, 68.f, 95.f, 133.f, 165.f, 192.f, 218.f, 255.f,
                               290.f, 326.f, 352.f, 384.f, 399.f, 422.f, 432.f, 442.f, 455.f};
    const int n = sizeof(bl) / sizeof(bl[0]);
    if (norm <= bl[0]) return nt[0];
    for (int i = 1; i < n; i++)
        if (norm <= bl[i]) return nt[i - 1] + (nt[i] - nt[i - 1]) * (norm - bl[i - 1]) / (bl[i] - bl[i - 1]);
    return nt[n - 1];
}
}  // namespace

Antispoof::Verdict Antispoof::decideLight(const LightProbe::Result& r, float faceBoxW) {
    Verdict v;
    constexpr float kGamma = 2.2f;
    const float K = prop("persist.vendor.face.pad_light_k", 1.95e-3f);
    const float ratioMax = prop("persist.vendor.face.pad_light_ratio", 0.5f);
    const float absGap = prop("persist.vendor.face.pad_light_gap", 0.05f);
    if (!r.ran || r.bmax <= 0 || r.b1 <= r.b0 || faceBoxW < 60) return v;
    if (r.faceBase < 45.f || r.faceBase > 110.f) return v;
    if (r.faceBase * (1.f + r.faceGain) > 235.f) return v;
    const float dL = displayNits((float)r.b1 / r.bmax) - displayNits((float)r.b0 / r.bmax);
    const float pred = std::pow(1.f + K * dL * faceBoxW * faceBoxW / std::pow(r.faceBase, kGamma), 1.f / kGamma) - 1.f;
    if (pred < 0.08f) return v;
    if (r.faceGain < ratioMax * pred && pred - r.faceGain >= absGap) {
        v.pass = false;
        v.reason = "no response to the screen light (gain " + std::to_string(r.faceGain) + " vs " +
                   std::to_string(pred) + " expected for a real face)";
    }
    LOG(INFO) << "light decision " << (v.pass ? "PASS" : "REJECT") << " gain=" << r.faceGain << " predicted=" << pred
              << " ratio=" << r.faceGain / pred << " luma0=" << r.faceBase << " dL=" << dL << " w=" << faceBoxW
              << (v.pass ? "" : " why: " + v.reason);
    return v;
}

void Antispoof::logLight(const LightProbe::Result& r) {
    calibRow("L," + std::to_string(r.ran) + "," + std::to_string(r.frames) + "," + std::to_string(r.faceBase) + "," +
             std::to_string(r.ctxBase) + "," + std::to_string(r.faceGain) + "," + std::to_string(r.ctxGain) + "," +
             std::to_string(r.faceR) + "," + std::to_string(r.ctxR) + "," + std::to_string(r.lag) + "," + r.timeline);
    LOG(INFO) << "light probe ran=" << r.ran << " frames=" << r.frames << " face " << r.faceBase << " gain "
              << r.faceGain << " r=" << r.faceR << " | ctx " << r.ctxBase << " gain " << r.ctxGain << " r=" << r.ctxR
              << " lag=" << r.lag;
}

Antispoof::Verdict Antispoof::decideEnrollment(const std::vector<Sample>& steps,
                                               std::vector<std::vector<float>>* keep) {
    Verdict v;
    const float liveMin = prop("persist.vendor.face.pad_live_min", 0.30f);
    int n = 0;
    float sum = 0;
    for (const Sample& s : steps) {
        if (!s.face || s.live < 0) continue;
        n++;
        sum += s.live;
        if (!s.emb.empty() && s.live >= 0.30f) keep->push_back(s.emb);
    }
    if (n < 3) {
        v.pass = false;
        v.reason = "too few usable enrollment frames for the presentation-attack check";
    } else if (sum / n < liveMin) {
        v.pass = false;
        v.reason = "enrollment liveness " + std::to_string(sum / n) + " < " + std::to_string(liveMin);
    }
    LOG(INFO) << "enrollment check " << (v.pass ? "PASS" : "REJECT") << " frames=" << n
              << " live=" << (n ? sum / n : 0.f) << " embeddings=" << keep->size();
    return v;
}

}  // namespace x6837::face
