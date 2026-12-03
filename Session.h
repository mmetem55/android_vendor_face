// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/face/BnSession.h>
#include <aidl/android/hardware/biometrics/face/ISessionCallback.h>
#include <cutils/native_handle.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "Lockout.h"
#include "TemplateStore.h"

namespace x6837::face {

namespace aidl_face = aidl::android::hardware::biometrics::face;
namespace aidl_common = aidl::android::hardware::biometrics::common;
namespace aidl_km = aidl::android::hardware::keymaster;

// Enrollment and authentication session.
class Session : public aidl_face::BnSession, public std::enable_shared_from_this<Session> {
  public:
    Session(int sensorId, int userId, std::shared_ptr<aidl_face::ISessionCallback> cb);
    ~Session() override;

    ndk::ScopedAStatus generateChallenge() override;
    ndk::ScopedAStatus revokeChallenge(int64_t challenge) override;
    ndk::ScopedAStatus getEnrollmentConfig(aidl_face::EnrollmentType type,
                                           std::vector<aidl_face::EnrollmentStageConfig>* out) override;
    ndk::ScopedAStatus enroll(const aidl_km::HardwareAuthToken& hat, aidl_face::EnrollmentType type,
                              const std::vector<aidl_face::Feature>& features,
                              const std::optional<aidl::android::hardware::common::NativeHandle>& preview,
                              std::shared_ptr<aidl_common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus authenticate(int64_t operationId,
                                    std::shared_ptr<aidl_common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus detectInteraction(std::shared_ptr<aidl_common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus enumerateEnrollments() override;
    ndk::ScopedAStatus removeEnrollments(const std::vector<int32_t>& ids) override;
    ndk::ScopedAStatus getFeatures() override;
    ndk::ScopedAStatus setFeature(const aidl_km::HardwareAuthToken& hat, aidl_face::Feature feature,
                                  bool enabled) override;
    ndk::ScopedAStatus getAuthenticatorId() override;
    ndk::ScopedAStatus invalidateAuthenticatorId() override;
    ndk::ScopedAStatus resetLockout(const aidl_km::HardwareAuthToken& hat) override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus authenticateWithContext(int64_t operationId,
                                               const aidl_common::OperationContext& context,
                                               std::shared_ptr<aidl_common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus enrollWithContext(const aidl_km::HardwareAuthToken& hat,
                                         aidl_face::EnrollmentType type,
                                         const std::vector<aidl_face::Feature>& features,
                                         const std::optional<aidl::android::hardware::common::NativeHandle>& preview,
                                         const aidl_common::OperationContext& context,
                                         std::shared_ptr<aidl_common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus detectInteractionWithContext(
            const aidl_common::OperationContext& context,
            std::shared_ptr<aidl_common::ICancellationSignal>* out) override;
    ndk::ScopedAStatus onContextChanged(const aidl_common::OperationContext& context) override;

    void cancelOperation(uint64_t id);

  private:
    struct Operation {
        std::thread thread;
        std::atomic<bool> cancel{false};
        uint64_t id = 0;
    };

    ndk::ScopedAStatus startEnroll(const aidl_km::HardwareAuthToken& hat, aidl_face::EnrollmentType type,
                                   const std::optional<aidl::android::hardware::common::NativeHandle>& preview,
                                   std::shared_ptr<aidl_common::ICancellationSignal>* out);
    void runEnroll(Operation* op, bool attention, native_handle_t* preview, int64_t challenge);
    void runAuthenticate(Operation* op, int64_t operationId);
    void stopOperationLocked();

    bool checkCredentialHat(const aidl_km::HardwareAuthToken& hat, bool needChallenge);
    bool hasEnrollment() const;
    bool attentionEnabled() const;
    void setAttention(bool enabled);
    int64_t authenticatorId();
    void newAuthenticatorId();
    std::string dir() const;
    bool frontCameraPowered() const;

    const int mSensorId;
    const int mUserId;
    std::shared_ptr<aidl_face::ISessionCallback> mCb;

    std::mutex mLock;
    std::unique_ptr<Operation> mOp;
    uint64_t mNextOpId = 1;

    int64_t mChallenge = 0;
    bool mChallengeValid = false;
    std::chrono::steady_clock::time_point mChallengeTime;

    Lockout mLockout;

    Lockout::State lockState(int64_t* remainingMs);
    void reportAuthFailure();
    void clearLockout();

    TemplateStore mStore;
    std::string mStoreDir;
};

class CancelSignal : public aidl_common::BnCancellationSignal {
  public:
    CancelSignal(std::weak_ptr<Session> s, uint64_t id) : mSession(std::move(s)), mId(id) {}
    ndk::ScopedAStatus cancel() override {
        if (auto s = mSession.lock()) s->cancelOperation(mId);
        return ndk::ScopedAStatus::ok();
    }

  private:
    std::weak_ptr<Session> mSession;
    uint64_t mId;
};

}  // namespace x6837::face
