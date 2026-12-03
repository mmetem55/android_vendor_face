// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <android/native_window.h>
#include <cutils/native_handle.h>
#include <media/NdkImageReader.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace x6837::face {

// Camera2 NDK capture of the front camera.
class FaceCamera {
  public:
    static constexpr int kWidth = 640;
    static constexpr int kHeight = 480;

    FaceCamera() = default;
    ~FaceCamera();

    bool start(const std::string& cameraId, native_handle_t* preview);
    void stop();

    bool waitFrame(uint64_t* lastSeq, std::vector<uint8_t>* out, int timeoutMs);
    bool setAeLock(bool lock);
    void setFrameTap(std::function<void(const uint8_t*)> tap);

  private:
    static void onImage(void* ctx, AImageReader* reader);
    void handleImage(AImageReader* reader);

    ACameraManager* mManager = nullptr;
    ACameraDevice* mDevice = nullptr;
    AImageReader* mReader = nullptr;
    native_handle_t* mReaderWindow = nullptr;
    ACaptureSessionOutputContainer* mOutputs = nullptr;
    ACaptureSessionOutput* mReaderOutput = nullptr;
    ACaptureSessionOutput* mPreviewOutput = nullptr;
    ACameraOutputTarget* mReaderTarget = nullptr;
    ACameraOutputTarget* mPreviewTarget = nullptr;
    ACaptureRequest* mRequest = nullptr;
    ACameraCaptureSession* mSession = nullptr;
    bool mRunning = false;
    std::function<void(const uint8_t*)> mTap;

    std::mutex mFrameLock;
    std::condition_variable mFrameCv;
    std::vector<uint8_t> mFrame;
    uint64_t mSeq = 0;
};

}  // namespace x6837::face
