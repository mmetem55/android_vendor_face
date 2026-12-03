// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal.Guard"

#include "FaceGuard.h"

#include <android-base/logging.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstring>

namespace x6837::face {

FaceGuard& FaceGuard::get() {
    static FaceGuard g;
    return g;
}

int FaceGuard::fd() {
    std::lock_guard<std::mutex> l(mLock);
    if (mFd >= 0 || mTried) return mFd;
    mTried = true;
    mFd = open("/dev/tran_faceguard", O_RDWR | O_CLOEXEC);
    if (mFd < 0) {
        PLOG(WARNING) << "/dev/tran_faceguard unavailable: kernel side face security disabled";
        return -1;
    }
    if (ioctl(mFd, FG_IOC_CAPS, &mCaps) != 0) mCaps = 0;
    LOG(INFO) << "tran_faceguard caps=0x" << std::hex << mCaps;
    return mFd;
}

bool FaceGuard::ioc(unsigned long req, void* arg, int* err) {
    int f = fd();
    if (f < 0) {
        if (err) *err = ENODEV;
        return false;
    }
    int r = ioctl(f, req, arg);
    if (r != 0) {
        if (err) *err = errno;
        return false;
    }
    return true;
}

bool FaceGuard::hasAudit() { return fd() >= 0 && (mCaps & FG_CAP_SENSOR_AUDIT); }
bool FaceGuard::hasSeal() { return fd() >= 0 && (mCaps & FG_CAP_SEAL); }

static FaceGuard::Lock toLock(const fg_lockout& lo, int64_t* ms) {
    if (ms) *ms = static_cast<int64_t>(lo.remaining_ms);
    switch (lo.state) {
        case FG_LOCK_TIMED: return FaceGuard::Lock::TIMED;
        case FG_LOCK_PERMANENT: return FaceGuard::Lock::PERMANENT;
        default: return FaceGuard::Lock::NONE;
    }
}

FaceGuard::Lock FaceGuard::lockout(int64_t* ms) {
    fg_lockout lo{};
    if (!ioc(FG_IOC_LOCKOUT_QUERY, &lo)) return Lock::UNKNOWN;
    return toLock(lo, ms);
}

FaceGuard::Lock FaceGuard::reportFailure(int64_t* ms) {
    fg_lockout lo{};
    if (!ioc(FG_IOC_LOCKOUT_FAIL, &lo)) return Lock::UNKNOWN;
    return toLock(lo, ms);
}

void FaceGuard::reportSuccess() { ioc(FG_IOC_LOCKOUT_OK, nullptr); }
void FaceGuard::resetLockout() { ioc(FG_IOC_LOCKOUT_RESET, nullptr); }

bool FaceGuard::beginSession(uint64_t* nonce) {
    fg_session s{};
    int err = 0;
    if (!ioc(FG_IOC_SESSION_BEGIN, &s, &err)) {
        LOG(WARNING) << "session begin refused: " << strerror(err);
        return false;
    }
    *nonce = s.nonce;
    return true;
}

bool FaceGuard::attest(uint64_t nonce, const uint8_t data[32], uint8_t mac[32]) {
    fg_attest a{};
    a.nonce = nonce;
    memcpy(a.data, data, 32);
    int err = 0;
    if (!ioc(FG_IOC_ATTEST, &a, &err)) {
        LOG(WARNING) << "attestation refused: " << strerror(err);
        return false;
    }
    memcpy(mac, a.mac, 32);
    return true;
}

bool FaceGuard::seal(uint32_t user, const std::vector<uint8_t>& plain, std::vector<uint8_t>* blob) {
    if (plain.empty() || plain.size() > FG_SEAL_MAX) return false;
    blob->assign(plain.size() + FG_SEAL_OVERHEAD, 0);
    fg_seal s{};
    s.in = reinterpret_cast<uintptr_t>(plain.data());
    s.in_len = plain.size();
    s.out = reinterpret_cast<uintptr_t>(blob->data());
    s.out_cap = blob->size();
    s.user = user;
    int err = 0;
    if (!ioc(FG_IOC_SEAL, &s, &err)) {
        LOG(ERROR) << "seal failed: " << strerror(err);
        return false;
    }
    blob->resize(s.out_len);
    return true;
}

bool FaceGuard::unseal(uint32_t user, const std::vector<uint8_t>& blob, std::vector<uint8_t>* plain) {
    if (blob.size() <= FG_SEAL_OVERHEAD) return false;
    plain->assign(blob.size() - FG_SEAL_OVERHEAD, 0);
    fg_seal s{};
    s.in = reinterpret_cast<uintptr_t>(blob.data());
    s.in_len = blob.size();
    s.out = reinterpret_cast<uintptr_t>(plain->data());
    s.out_cap = plain->size();
    s.user = user;
    int err = 0;
    if (!ioc(FG_IOC_UNSEAL, &s, &err)) {
        LOG(ERROR) << "unseal failed: " << strerror(err);
        memset(plain->data(), 0, plain->size());
        return false;
    }
    plain->resize(s.out_len);
    return true;
}

}  // namespace x6837::face
