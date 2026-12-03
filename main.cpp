// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "Face.h"
#include "StEngine.h"

int main() {
    if (!x6837::face::StEngine::get().initLicense()) LOG(ERROR) << "matcher license check failed";

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto face = ndk::SharedRefBase::make<x6837::face::Face>();
    const std::string name = std::string(x6837::face::Face::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(face->asBinder().get(), name.c_str());
    CHECK_EQ(status, STATUS_OK) << "failed to register " << name;
    LOG(INFO) << "registered " << name;

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
