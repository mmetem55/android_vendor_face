// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "tran_faceguard_uapi.h"

namespace x6837::face {

// Client of /dev/tran_faceguard: liveness attestation, kernel lockout and sealed storage.
class FaceGuard {
  public:
    static FaceGuard& get();

    bool hasAudit();
    bool hasSeal();

    enum class Lock { NONE, TIMED, PERMANENT, UNKNOWN };
    Lock lockout(int64_t* remainingMs);
    Lock reportFailure(int64_t* remainingMs);
    void reportSuccess();
    void resetLockout();

    bool beginSession(uint64_t* nonce);
    bool attest(uint64_t nonce, const uint8_t data[32], uint8_t mac[32]);

    bool seal(uint32_t user, const std::vector<uint8_t>& plain, std::vector<uint8_t>* blob);
    bool unseal(uint32_t user, const std::vector<uint8_t>& blob, std::vector<uint8_t>* plain);

  private:
    FaceGuard() = default;
    int fd();
    bool ioc(unsigned long req, void* arg, int* err = nullptr);

    std::mutex mLock;
    int mFd = -1;
    bool mTried = false;
    uint32_t mCaps = 0;
};

}  // namespace x6837::face
