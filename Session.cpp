// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal.Session"

#include "Session.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <cutils/native_handle.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <random>

#include "FaceCamera.h"
#include "FaceGuard.h"
#include "Antispoof.h"
#include "LightProbe.h"
#include "StEngine.h"

namespace x6837::face {

using aidl_face::AcquiredInfo;
using aidl_face::Error;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kEnrollmentId = 1;
constexpr auto kChallengeTtl = std::chrono::minutes(10);
constexpr int kAuthTimeoutMs = 10000;
constexpr int kEnrollTimeoutMs = 75000;
constexpr int kMaxMismatchFrames = 8;
constexpr int kEnrollStepPauseMs = 500;
constexpr int kMaxFrozenFrames = 4;
constexpr int kConfirmGapMs = 120;
constexpr const char* kTemplateFile = "template_file.data";
constexpr const char* kOcularFile = "feature_ocular.txt";
constexpr const char* kAuthIdFile = "authenticator_id";
constexpr const char* kFaceGuard = "/sys/kernel/tran_faceguard/front_in_use";

int64_t secureRandom64() {
    int64_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &v, sizeof(v)) != sizeof(v)) v = 0;
        close(fd);
    }
    if (v == 0) {
        std::random_device rd;
        v = (static_cast<int64_t>(rd()) << 32) ^ rd();
    }
    return v;
}

AcquiredInfo aidlAcquired(int hidl) {
    if (hidl == 22) return AcquiredInfo::VENDOR;
    return static_cast<AcquiredInfo>(hidl + 1);
}

native_handle_t* toNativeHandle(const aidl::android::hardware::common::NativeHandle& h) {
    native_handle_t* nh = native_handle_create(h.fds.size(), h.ints.size());
    if (!nh) return nullptr;
    for (size_t i = 0; i < h.fds.size(); i++) nh->data[i] = dup(h.fds[i].get());
    for (size_t i = 0; i < h.ints.size(); i++) nh->data[h.fds.size() + i] = h.ints[i];
    return nh;
}

void freeNativeHandle(native_handle_t* nh) {
    if (!nh) return;
    native_handle_close(nh);
    native_handle_delete(nh);
}

uint64_t framePrint(const std::vector<uint8_t>& nv21) {
    uint64_t h = 1469598103934665603ULL;
    const size_t y = static_cast<size_t>(FaceCamera::kWidth) * FaceCamera::kHeight;
    for (size_t i = 0; i < y && i < nv21.size(); i += 13) h = (h ^ nv21[i]) * 1099511628211ULL;
    return h;
}

ndk::ScopedAStatus ok() { return ndk::ScopedAStatus::ok(); }

}  // namespace

Session::Session(int sensorId, int userId, std::shared_ptr<aidl_face::ISessionCallback> cb)
    : mSensorId(sensorId), mUserId(userId), mCb(std::move(cb)), mStore(userId) {
    mStoreDir = mStore.prepare();
    StEngine::get().open(mStoreDir);
}

Session::~Session() {
    std::lock_guard<std::mutex> g(mLock);
    stopOperationLocked();
}

std::string Session::dir() const {
    return "/data/vendor_de/" + std::to_string(mUserId) + "/facedata";
}

bool Session::hasEnrollment() const { return mStore.exists(); }

bool Session::attentionEnabled() const {
    std::string v;
    if (!android::base::ReadFileToString(dir() + "/" + kOcularFile, &v)) return true;
    return !v.empty() && v[0] == '1';
}

void Session::setAttention(bool enabled) {
    android::base::WriteStringToFile(enabled ? "1" : "0", dir() + "/" + kOcularFile);
}

int64_t Session::authenticatorId() {
    std::string v;
    int64_t id = 0;
    if (android::base::ReadFileToString(dir() + "/" + kAuthIdFile, &v) && v.size() == sizeof(id)) {
        memcpy(&id, v.data(), sizeof(id));
        return id;
    }
    return 0;
}

void Session::newAuthenticatorId() {
    int64_t id = secureRandom64();
    android::base::WriteStringToFile(std::string(reinterpret_cast<char*>(&id), sizeof(id)),
                                     dir() + "/" + kAuthIdFile);
}

bool Session::frontCameraPowered() const {
    std::string v;
    if (!android::base::ReadFileToString(kFaceGuard, &v)) return true;
    return !v.empty() && v[0] == '1';
}

bool Session::checkCredentialHat(const aidl_km::HardwareAuthToken& hat, bool needChallenge) {
    if ((static_cast<int32_t>(hat.authenticatorType) & static_cast<int32_t>(aidl_km::HardwareAuthenticatorType::PASSWORD)) == 0) {
        LOG(WARNING) << "HAT is not a credential token";
        return false;
    }
    if (needChallenge) {
        std::lock_guard<std::mutex> g(mLock);
        if (!mChallengeValid || hat.challenge != mChallenge || Clock::now() - mChallengeTime > kChallengeTtl) {
            LOG(WARNING) << "HAT challenge mismatch/expired";
            return false;
        }
    }
    return true;
}

Lockout::State Session::lockState(int64_t* ms) {
    FaceGuard::Lock l = FaceGuard::get().lockout(ms);
    if (l == FaceGuard::Lock::UNKNOWN) return mLockout.state(ms);
    return l == FaceGuard::Lock::PERMANENT ? Lockout::State::PERMANENT
         : l == FaceGuard::Lock::TIMED ? Lockout::State::TIMED : Lockout::State::NONE;
}

void Session::reportAuthFailure() {
    int64_t ms;
    if (FaceGuard::get().reportFailure(&ms) == FaceGuard::Lock::UNKNOWN) mLockout.onFailure();
}

void Session::clearLockout() {
    FaceGuard::get().resetLockout();
    mLockout.reset();
}

ndk::ScopedAStatus Session::generateChallenge() {
    int64_t c;
    {
        std::lock_guard<std::mutex> g(mLock);
        mChallenge = secureRandom64();
        mChallengeValid = true;
        mChallengeTime = Clock::now();
        c = mChallenge;
    }
    mCb->onChallengeGenerated(c);
    return ok();
}

ndk::ScopedAStatus Session::revokeChallenge(int64_t challenge) {
    {
        std::lock_guard<std::mutex> g(mLock);
        if (mChallengeValid && mChallenge == challenge) mChallengeValid = false;
    }
    mCb->onChallengeRevoked(challenge);
    return ok();
}

ndk::ScopedAStatus Session::getEnrollmentConfig(aidl_face::EnrollmentType,
                                                std::vector<aidl_face::EnrollmentStageConfig>* out) {
    out->clear();
    return ok();
}

void Session::stopOperationLocked() {
    if (mOp) {
        mOp->cancel = true;
        if (mOp->thread.joinable()) mOp->thread.join();
        mOp.reset();
    }
}

void Session::cancelOperation(uint64_t id) {
    std::unique_ptr<Operation> op;
    {
        std::lock_guard<std::mutex> g(mLock);
        if (!mOp || mOp->id != id) return;
        op = std::move(mOp);
    }
    op->cancel = true;
    if (op->thread.joinable()) op->thread.join();
}

ndk::ScopedAStatus Session::enroll(const aidl_km::HardwareAuthToken& hat, aidl_face::EnrollmentType type,
                                   const std::vector<aidl_face::Feature>&,
                                   const std::optional<aidl::android::hardware::common::NativeHandle>& preview,
                                   std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    return startEnroll(hat, type, preview, out);
}

ndk::ScopedAStatus Session::enrollWithContext(const aidl_km::HardwareAuthToken& hat,
                                              aidl_face::EnrollmentType type,
                                              const std::vector<aidl_face::Feature>&,
                                              const std::optional<aidl::android::hardware::common::NativeHandle>& preview,
                                              const aidl_common::OperationContext&,
                                              std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    return startEnroll(hat, type, preview, out);
}

ndk::ScopedAStatus Session::startEnroll(const aidl_km::HardwareAuthToken& hat, aidl_face::EnrollmentType type,
                                        const std::optional<aidl::android::hardware::common::NativeHandle>& preview,
                                        std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    if (!checkCredentialHat(hat, true)) {
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), 0);
        return ok();
    }
    const int64_t challengeForAttest = hat.challenge;
    {
        std::lock_guard<std::mutex> g(mLock);
        mChallengeValid = false;
    }

    native_handle_t* nh = preview ? toNativeHandle(*preview) : nullptr;
    const bool attention = type != aidl_face::EnrollmentType::ACCESSIBILITY;

    std::lock_guard<std::mutex> g(mLock);
    stopOperationLocked();
    mOp = std::make_unique<Operation>();
    mOp->id = mNextOpId++;
    Operation* op = mOp.get();
    op->thread = std::thread([this, op, attention, nh, challengeForAttest] {
        runEnroll(op, attention, nh, challengeForAttest);
        freeNativeHandle(nh);
    });
    *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), op->id);
    return ok();
}

void Session::runEnroll(Operation* op, bool attention, native_handle_t* preview, int64_t challenge) {
    StEngine& st = StEngine::get();
    FaceGuard& guard = FaceGuard::get();
    FaceCamera cam;
    if (!st.open(mStoreDir) || !st.beginEnroll()) {
        mCb->onError(Error::HW_UNAVAILABLE, 0);
        return;
    }
    const bool audited = guard.hasAudit();
    uint64_t nonce = 0;
    if (audited && !guard.beginSession(&nonce)) {
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        return;
    }
    const std::string camId = android::base::GetProperty("ro.vendor.face.camera_id", "1");
    if (!cam.start(camId, preview)) {
        mCb->onError(Error::HW_UNAVAILABLE, 0);
        return;
    }

    uint64_t seq = 0;
    std::vector<uint8_t> buf;
    int steps = 0;
    bool first = true;
    auto deadline = Clock::now() + std::chrono::milliseconds(kEnrollTimeoutMs);
    bool finished = false;
    uint64_t lastPrint = 0;
    int frozen = 0;
    bool replay = false;
    Antispoof& pad = Antispoof::get();
    const bool padOn = pad.mode() != Antispoof::Mode::OFF && pad.usable();
    std::vector<Antispoof::Sample> padSamples;

    while (!op->cancel && Clock::now() < deadline) {
        if (!cam.waitFrame(&seq, &buf, 500)) continue;
        if (!frontCameraPowered()) continue;
        uint64_t fp = framePrint(buf);
        if (fp == lastPrint && ++frozen >= kMaxFrozenFrames) {
            replay = true;
            break;
        }
        if (fp != lastPrint) frozen = 0;
        lastPrint = fp;
        if (first) {
            first = false;
            aidl_face::EnrollmentFrame f;
            f.stage = aidl_face::EnrollmentStage::FIRST_FRAME_RECEIVED;
            f.data.acquiredInfo = AcquiredInfo::FIRST_FRAME_RECEIVED;
            mCb->onEnrollmentFrame(f);
        }
        EnrollOutcome o = st.enrollFrame(Frame{buf.data(), FaceCamera::kWidth, FaceCamera::kHeight});
        if (o.kind == EnrollKind::STEP) {
            steps++;
            if (padOn) padSamples.push_back(pad.analyze(buf.data(), FaceCamera::kWidth, FaceCamera::kHeight, 2));
            int remaining = StEngine::kEnrollImages - steps;
            if (remaining < 1) remaining = 1;
            mCb->onEnrollmentProgress(kEnrollmentId, remaining);
            std::this_thread::sleep_for(std::chrono::milliseconds(kEnrollStepPauseMs));
        } else if (o.kind == EnrollKind::DONE) {
            finished = true;
            break;
        } else if (o.kind == EnrollKind::ACQUIRED) {
            aidl_face::EnrollmentFrame f;
            f.stage = aidl_face::EnrollmentStage::WAITING_FOR_CENTERING;
            f.data.acquiredInfo = aidlAcquired(o.hidlAcquired);
            if (f.data.acquiredInfo == AcquiredInfo::VENDOR) f.data.vendorCode = o.raw;
            mCb->onEnrollmentFrame(f);
        }
    }

    std::vector<std::vector<float>> keepEmb;
    bool padRejected = false;
    if (finished && padOn) {
        Antispoof::Verdict pv = pad.decideEnrollment(padSamples, &keepEmb);
        if (!pv.pass) {
            LOG(ERROR) << "enrollment: " << pv.reason;
            padRejected = pad.mode() == Antispoof::Mode::ENFORCE;
        }
    }
    for (auto& smp : padSamples) {
        if (!smp.emb.empty()) memset_explicit(smp.emb.data(), 0, smp.emb.size() * sizeof(float));
    }

    bool attested = true;
    if (finished && audited) {
        uint8_t data[32] = {}, mac[32];
        memcpy(data, &challenge, sizeof(challenge));
        attested = guard.attest(nonce, data, mac);
    }
    cam.stop();
    if (!buf.empty()) memset_explicit(buf.data(), 0, buf.size());

    if (op->cancel) {
        st.deleteAll();
        mStore.remove();
        mCb->onError(Error::CANCELED, 0);
    } else if (replay || padRejected || (finished && !attested)) {
        LOG(ERROR) << "enrollment rejected: "
                   << (replay ? "frozen/replayed frames" : padRejected ? "presentation attack suspected" : "no live sensor proof");
        st.deleteAll();
        mStore.remove();
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
    } else if (finished) {
        if (!mStore.commit()) {
            LOG(ERROR) << "could not seal the template";
            st.deleteAll();
            mStore.remove();
            mCb->onError(Error::UNABLE_TO_PROCESS, 0);
            return;
        }
        if (!mStore.saveEmbeddings(keepEmb)) LOG(WARNING) << "could not store the second-recognizer embeddings";
        for (auto& e : keepEmb) memset_explicit(e.data(), 0, e.size() * sizeof(float));
        setAttention(attention);
        newAuthenticatorId();
        clearLockout();
        mCb->onEnrollmentProgress(kEnrollmentId, 0);
    } else {
        st.deleteAll();
        mStore.remove();
        mCb->onError(Error::TIMEOUT, 0);
    }
}

ndk::ScopedAStatus Session::authenticate(int64_t operationId,
                                         std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    int64_t ms = 0;
    Lockout::State ls = lockState(&ms);
    if (ls == Lockout::State::PERMANENT) {
        mCb->onLockoutPermanent();
        *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), 0);
        return ok();
    }
    if (ls == Lockout::State::TIMED) {
        mCb->onLockoutTimed(ms);
        *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), 0);
        return ok();
    }
    if (!hasEnrollment()) {
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), 0);
        return ok();
    }

    std::lock_guard<std::mutex> g(mLock);
    stopOperationLocked();
    mOp = std::make_unique<Operation>();
    mOp->id = mNextOpId++;
    Operation* op = mOp.get();
    op->thread = std::thread([this, op, operationId] { runAuthenticate(op, operationId); });
    *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), op->id);
    return ok();
}

ndk::ScopedAStatus Session::authenticateWithContext(int64_t operationId, const aidl_common::OperationContext&,
                                                    std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    return authenticate(operationId, out);
}

void Session::runAuthenticate(Operation* op, int64_t operationId) {
    StEngine& st = StEngine::get();
    FaceGuard& guard = FaceGuard::get();
    FaceCamera cam;
    if (!st.open(mStoreDir)) {
        mCb->onError(Error::HW_UNAVAILABLE, 0);
        return;
    }
    const bool audited = guard.hasAudit();
    uint64_t nonce = 0;
    if (audited && !guard.beginSession(&nonce)) {
        int64_t ms = 0;
        Lockout::State ls = lockState(&ms);
        if (ls == Lockout::State::PERMANENT) mCb->onLockoutPermanent();
        else if (ls == Lockout::State::TIMED) mCb->onLockoutTimed(ms);
        else mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        return;
    }
    const std::string camId = android::base::GetProperty("ro.vendor.face.camera_id", "1");
    if (!cam.start(camId, nullptr)) {
        mCb->onError(Error::HW_UNAVAILABLE, 0);
        return;
    }
    const bool attention = attentionEnabled();
    Antispoof& pad = Antispoof::get();
    const bool padOn = pad.mode() != Antispoof::Mode::OFF && pad.usable();
    if (pad.mode() != Antispoof::Mode::OFF && !padOn)
        LOG(ERROR) << "presentation-attack models are missing: running with the matcher only";
    std::vector<std::vector<float>> enrolledEmb;
    if (padOn) {
        enrolledEmb = mStore.loadEmbeddings();
        if (enrolledEmb.empty() && pad.hasEmbedder())
            LOG(WARNING) << "no second-recognizer embeddings stored: re-enroll the face to enable them";
    }
    std::vector<Antispoof::Sample> padConfirm;
    const bool padCalib = android::base::GetBoolProperty("persist.vendor.face.pad_calib", false);
    const std::string lightMode = android::base::GetProperty("persist.vendor.face.pad_light", "off");
    bool lightDone = false;
    bool lightRejected = false;
    LightProbe probe;
    bool probing = padOn && lightMode != "off" && probe.start(&cam);
    Clock::time_point lastTrack{};
    bool padRejected = false;

    uint64_t seq = 0;
    std::vector<uint8_t> buf;
    int mismatches = 0;
    bool matched = false;
    bool suspicious = false;
    bool notDetectedReported = false;
    int frozen = 0;
    uint64_t lastPrint = 0, candPrint = 0;
    Clock::time_point candTime{};
    bool haveCand = false;
    auto deadline = Clock::now() + std::chrono::milliseconds(kAuthTimeoutMs);

    while (!op->cancel && Clock::now() < deadline) {
        if (!cam.waitFrame(&seq, &buf, 500)) continue;
        if (!frontCameraPowered()) continue;

        uint64_t fp = framePrint(buf);
        if (fp == lastPrint) {
            if (++frozen >= kMaxFrozenFrames) {
                suspicious = true;
                break;
            }
            continue;
        }
        frozen = 0;
        lastPrint = fp;

        VerifyKind v = st.verifyFrame(Frame{buf.data(), FaceCamera::kWidth, FaceCamera::kHeight}, attention);
        if (v == VerifyKind::MATCH) {
            if (!haveCand) {
                haveCand = true;
                candTime = Clock::now();
                candPrint = fp;
                padConfirm.clear();
                if (padOn) {
                    padConfirm.push_back(pad.analyze(buf.data(), FaceCamera::kWidth, FaceCamera::kHeight, 1));
                }
            } else if (fp != candPrint &&
                       Clock::now() - candTime >= std::chrono::milliseconds(kConfirmGapMs)) {
                matched = true;
                if (padOn) {
                    padConfirm.push_back(pad.analyze(buf.data(), FaceCamera::kWidth, FaceCamera::kHeight, 2));
                    if (probing && !lightDone && padConfirm.back().face) {
                        for (int i = 0; i < 80 && !probe.ready(); i++)
                            std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        lightDone = true;
                        LightProbe::Result lr = probe.evaluate(padConfirm.back().raw);
                        pad.logLight(lr);
                        if (lightMode == "enforce" && !pad.decideLight(lr, padConfirm.back().box.w).pass && pad.mode() == Antispoof::Mode::ENFORCE)
                            lightRejected = true;
                    }
                    Antispoof::Verdict pv = pad.decide(padConfirm, enrolledEmb);
                    if (lightRejected) pv.pass = false;
                    if (!pv.pass && pad.mode() == Antispoof::Mode::ENFORCE) {
                        matched = false;
                        padRejected = true;
                        suspicious = true;
                    }
                }
                break;
            }
        } else {
            haveCand = false;
            if (padOn && padCalib && v == VerifyKind::NOT_MATCHED &&
                Clock::now() - lastTrack >= std::chrono::milliseconds(300)) {
                lastTrack = Clock::now();
                Antispoof::Sample cs = pad.analyze(buf.data(), FaceCamera::kWidth, FaceCamera::kHeight, 2, &enrolledEmb);
                if (probing && !lightDone && cs.face && probe.ready()) {
                    lightDone = true;
                    pad.logLight(probe.evaluate(cs.raw));
                }
            }
            if (v == VerifyKind::NOT_MATCHED) {
                if (++mismatches >= kMaxMismatchFrames) break;
            } else if (v == VerifyKind::NO_FACE && !notDetectedReported) {
                notDetectedReported = true;
                aidl_face::AuthenticationFrame f;
                f.data.acquiredInfo = AcquiredInfo::NOT_DETECTED;
                mCb->onAuthenticationFrame(f);
            }
        }
    }

    uint8_t mac[32] = {};
    if (matched && audited) {
        uint8_t data[32] = {};
        int32_t enrollmentId = kEnrollmentId;
        memcpy(data, &operationId, sizeof(operationId));
        memcpy(data + 8, &enrollmentId, sizeof(enrollmentId));
        if (!guard.attest(nonce, data, mac)) {
            matched = false;
            suspicious = true;
        }
    }
    probe.stop();
    cam.stop();
    if (!buf.empty()) memset_explicit(buf.data(), 0, buf.size());
    for (auto& e : enrolledEmb) memset_explicit(e.data(), 0, e.size() * sizeof(float));
    for (auto& smp : padConfirm) {
        if (!smp.emb.empty()) memset_explicit(smp.emb.data(), 0, smp.emb.size() * sizeof(float));
    }
    (void)padRejected;

    if (op->cancel) {
        mCb->onError(Error::CANCELED, 0);
        return;
    }
    if (matched) {
        guard.reportSuccess();
        mLockout.onSuccess();
        aidl_km::HardwareAuthToken hat;
        hat.challenge = operationId;
        hat.authenticatorId = authenticatorId();
        hat.mac.assign(mac, mac + sizeof(mac));
        mCb->onAuthenticationSucceeded(kEnrollmentId, hat);
    } else if (mismatches > 0 || suspicious) {
        reportAuthFailure();
        mCb->onAuthenticationFailed();
        int64_t ms = 0;
        Lockout::State ls = lockState(&ms);
        if (ls == Lockout::State::PERMANENT) mCb->onLockoutPermanent();
        else if (ls == Lockout::State::TIMED) mCb->onLockoutTimed(ms);
    } else {
        mCb->onError(Error::TIMEOUT, 0);
    }
}

ndk::ScopedAStatus Session::detectInteraction(std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    mCb->onError(Error::UNABLE_TO_PROCESS, 0);
    *out = ndk::SharedRefBase::make<CancelSignal>(weak_from_this(), 0);
    return ok();
}

ndk::ScopedAStatus Session::detectInteractionWithContext(const aidl_common::OperationContext&,
                                                         std::shared_ptr<aidl_common::ICancellationSignal>* out) {
    return detectInteraction(out);
}

ndk::ScopedAStatus Session::enumerateEnrollments() {
    std::vector<int32_t> ids;
    if (hasEnrollment()) ids.push_back(kEnrollmentId);
    mCb->onEnrollmentsEnumerated(ids);
    return ok();
}

ndk::ScopedAStatus Session::removeEnrollments(const std::vector<int32_t>& ids) {
    bool mine = ids.empty();
    for (int32_t id : ids) mine |= (id == kEnrollmentId);
    if (mine && hasEnrollment()) {
        StEngine::get().deleteAll();
        mStore.remove();
        unlink((dir() + "/" + kOcularFile).c_str());
        newAuthenticatorId();
    }
    mCb->onEnrollmentsRemoved(ids);
    return ok();
}

ndk::ScopedAStatus Session::getFeatures() {
    std::vector<aidl_face::Feature> f;
    if (hasEnrollment() && attentionEnabled()) f.push_back(aidl_face::Feature::REQUIRE_ATTENTION);
    mCb->onFeaturesRetrieved(f);
    return ok();
}

ndk::ScopedAStatus Session::setFeature(const aidl_km::HardwareAuthToken& hat, aidl_face::Feature feature,
                                       bool enabled) {
    if (!checkCredentialHat(hat, false) || !hasEnrollment() ||
        feature != aidl_face::Feature::REQUIRE_ATTENTION) {
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        return ok();
    }
    setAttention(enabled);
    mCb->onFeatureSet(feature);
    return ok();
}

ndk::ScopedAStatus Session::getAuthenticatorId() {
    mCb->onAuthenticatorIdRetrieved(hasEnrollment() ? authenticatorId() : 0);
    return ok();
}

ndk::ScopedAStatus Session::invalidateAuthenticatorId() {
    int64_t id = 0;
    if (hasEnrollment()) {
        newAuthenticatorId();
        id = authenticatorId();
    }
    mCb->onAuthenticatorIdInvalidated(id);
    return ok();
}

ndk::ScopedAStatus Session::resetLockout(const aidl_km::HardwareAuthToken& hat) {
    if (!checkCredentialHat(hat, false)) {
        mCb->onError(Error::UNABLE_TO_PROCESS, 0);
        return ok();
    }
    clearLockout();
    mCb->onLockoutCleared();
    return ok();
}

ndk::ScopedAStatus Session::close() {
    {
        std::lock_guard<std::mutex> g(mLock);
        stopOperationLocked();
    }
    mCb->onSessionClosed();
    return ok();
}

ndk::ScopedAStatus Session::onContextChanged(const aidl_common::OperationContext&) { return ok(); }

}  // namespace x6837::face
