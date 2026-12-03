// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal"

#include "Face.h"

#include <android-base/logging.h>

#include "Session.h"
#include "StEngine.h"

namespace x6837::face {

namespace aidl_face = aidl::android::hardware::biometrics::face;
namespace aidl_common = aidl::android::hardware::biometrics::common;

constexpr int kSensorId = 1;

ndk::ScopedAStatus Face::getSensorProps(std::vector<aidl_face::SensorProps>* out) {
    aidl_face::SensorProps p;
    p.commonProps.sensorId = kSensorId;
    p.commonProps.sensorStrength = aidl_common::SensorStrength::WEAK;
    p.commonProps.maxEnrollmentsPerUser = 1;
    aidl_common::ComponentInfo ci;
    ci.componentId = "face";
    ci.hardwareVersion = "gc32e1 (front RGB)";
    ci.firmwareVersion = "";
    ci.serialNumber = "";
    ci.softwareVersion = "SenseTime " + StEngine::get().version();
    p.commonProps.componentInfo.push_back(ci);
    p.sensorType = aidl_face::FaceSensorType::RGB;
    p.halControlsPreview = true;
    p.previewDisplayId = 0;
    p.enrollPreviewWidth = 480;
    p.enrollPreviewHeight = 640;
    p.enrollTranslationX = 0.0f;
    p.enrollTranslationY = 0.0f;
    p.enrollPreviewScale = 1.0f;
    p.supportsDetectInteraction = false;
    out->clear();
    out->push_back(p);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Face::createSession(int32_t sensorId, int32_t userId,
                                       const std::shared_ptr<aidl_face::ISessionCallback>& cb,
                                       std::shared_ptr<aidl_face::ISession>* out) {
    if (sensorId != kSensorId) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (mCurrent.lock()) {
        LOG(WARNING) << "createSession while another session is alive";
    }
    auto s = ndk::SharedRefBase::make<Session>(sensorId, userId, cb);
    mCurrent = s;
    *out = s;
    return ndk::ScopedAStatus::ok();
}

}  // namespace x6837::face
