// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal.St"

#include "StEngine.h"

#include <android-base/logging.h>
#include <android-base/file.h>

extern "C" {
typedef struct {
    const uint8_t* data;
    int format;
    int width;
    int height;
    int stride;
} st_image_t;

typedef struct {
    int left, top, right, bottom;
} st_rect_t;

const char* st_auth_get_version(void);
int st_face_init_license(const char* license);
void st_face_open_log(int level);
int st_auth_init(const char* path, unsigned flags);
int st_auth_deinit(void);
int st_auth_set_identifier(const char* id);
int st_auth_set_face_orientation(int orientation);
int st_auth_set_roi(const st_rect_t* roi);
int st_auth_set_faceid_image_number(int n);
int st_auth_reset(void);
int st_auth_delete_all_face(void);
int st_auth_enroll(const st_image_t* img, int mode, int* faceId);
int st_auth_unlock(const st_image_t* img, int mode, int a, int b);
}

namespace x6837::face {

namespace {
constexpr const char* kLicensePath = "/vendor/media/license.lic";
constexpr int kNv21 = 3;
constexpr int kOrientation = 8;
constexpr int kUnlockOk = 201;
constexpr st_rect_t kEnrollRoi = {96, 28, 544, 452};

st_image_t toImage(const Frame& f) {
    return st_image_t{f.data, kNv21, f.width, f.height, f.width};
}

int hidlAcquiredFor(int raw) {
    switch (raw) {
        case 2: return 22;
        case 0x67: case 0x68: return 19;
        case 0x69: return 22;
        case 0x71: return 6;
        case 0x72: return 7;
        case 0x73: return 9;
        case 0x74: return 8;
        case 0x75: return 21;
        case 0x78: return 5;
        case 0x79: return 4;
        case 0x7b: return 3;
        case 0x7c: return 2;
        case 0x7d: return 10;
        case 0x81: return 23;
        default: return 1;
    }
}
}  // namespace

StEngine& StEngine::get() {
    static StEngine engine;
    return engine;
}

bool StEngine::ensureLicense() {
    if (mLicensed) return true;
    std::string lic;
    if (!android::base::ReadFileToString(kLicensePath, &lic) || lic.size() < 100) {
        LOG(ERROR) << "cannot read license " << kLicensePath;
        return false;
    }
    int r = st_face_init_license(lic.c_str());
    if (r != 0) {
        LOG(ERROR) << "st_face_init_license failed: " << r;
        return false;
    }
    st_face_open_log(3);
    mLicensed = true;
    LOG(INFO) << "SenseTime " << st_auth_get_version();
    return true;
}

bool StEngine::initLicense() {
    std::lock_guard<std::mutex> g(mLock);
    return ensureLicense();
}

bool StEngine::open(const std::string& storeDir) {
    std::lock_guard<std::mutex> g(mLock);
    if (!ensureLicense()) return false;
    if (mStoreDir == storeDir) return true;
    if (!mStoreDir.empty()) st_auth_deinit();
    if (st_auth_init(storeDir.c_str(), 0) != 0 || st_auth_set_identifier("sensetime") != 0 ||
        st_auth_set_face_orientation(kOrientation) != 0) {
        LOG(ERROR) << "st_auth_init(" << storeDir << ") failed";
        mStoreDir.clear();
        return false;
    }
    mStoreDir = storeDir;
    return true;
}

std::string StEngine::version() {
    std::lock_guard<std::mutex> g(mLock);
    const char* v = mLicensed ? st_auth_get_version() : nullptr;
    return v ? v : "";
}

bool StEngine::beginEnroll() {
    std::lock_guard<std::mutex> g(mLock);
    if (mStoreDir.empty()) return false;
    st_auth_reset();
    st_auth_delete_all_face();
    if (st_auth_set_faceid_image_number(kEnrollImages) != 0) LOG(WARNING) << "set image number failed";
    return st_auth_set_roi(&kEnrollRoi) == 0;
}

EnrollOutcome StEngine::enrollFrame(const Frame& f) {
    std::lock_guard<std::mutex> g(mLock);
    st_image_t img = toImage(f);
    int faceId = -1;
    int raw = st_auth_enroll(&img, 4, &faceId);
    EnrollOutcome o;
    o.raw = raw;
    if (raw == 5 || raw == 0x65) {
        o.kind = EnrollKind::STEP;
    } else if (raw == 0 || raw == -0x3f0) {
        o.kind = EnrollKind::DONE;
    } else {
        o.kind = EnrollKind::ACQUIRED;
        o.hidlAcquired = hidlAcquiredFor(raw);
    }
    return o;
}

VerifyKind StEngine::verifyFrame(const Frame& f, bool requireAttention) {
    std::lock_guard<std::mutex> g(mLock);
    if (mStoreDir.empty()) return VerifyKind::ERROR;
    st_auth_reset();
    st_auth_set_roi(nullptr);
    st_image_t img = toImage(f);
    int r = st_auth_unlock(&img, requireAttention ? 4 : 5, 0, 0);
    if (r == kUnlockOk) return VerifyKind::MATCH;
    if (r == 1) return VerifyKind::NO_FACE;
    if (r == 2 || r == 3) return VerifyKind::NOT_MATCHED;
    return VerifyKind::ERROR;
}

bool StEngine::deleteAll() {
    std::lock_guard<std::mutex> g(mLock);
    if (mStoreDir.empty()) return false;
    st_auth_reset();
    st_auth_delete_all_face();
    return true;
}

}  // namespace x6837::face
