// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <aidl/android/hardware/biometrics/face/BnFace.h>

#include <memory>

namespace x6837::face {

class Session;

class Face : public aidl::android::hardware::biometrics::face::BnFace {
  public:
    ndk::ScopedAStatus getSensorProps(
            std::vector<aidl::android::hardware::biometrics::face::SensorProps>* out) override;
    ndk::ScopedAStatus createSession(
            int32_t sensorId, int32_t userId,
            const std::shared_ptr<aidl::android::hardware::biometrics::face::ISessionCallback>& cb,
            std::shared_ptr<aidl::android::hardware::biometrics::face::ISession>* out) override;

  private:
    std::weak_ptr<Session> mCurrent;
};

}  // namespace x6837::face
