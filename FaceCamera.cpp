// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "FaceHal.Cam"

#include "FaceCamera.h"

#include <android-base/logging.h>
#include <android/hardware_buffer.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>

#include <chrono>
#include <cstring>

namespace x6837::face {

namespace {
ANativeWindow* win(native_handle_t* h) { return reinterpret_cast<ANativeWindow*>(h); }

void onDisconnected(void*, ACameraDevice*) { LOG(WARNING) << "camera disconnected"; }
void onError(void*, ACameraDevice*, int error) { LOG(ERROR) << "camera error " << error; }
void onClosed(void*, ACameraCaptureSession*) {}
void onReady(void*, ACameraCaptureSession*) {}
void onActive(void*, ACameraCaptureSession*) {}
}  // namespace

FaceCamera::~FaceCamera() { stop(); }

bool FaceCamera::start(const std::string& cameraId, native_handle_t* preview) {
    if (mRunning) return false;

    mManager = ACameraManager_create();
    if (!mManager) {
        LOG(ERROR) << "ACameraManager_create failed";
        return false;
    }

    ACameraDevice_StateCallbacks devCb = {nullptr, onDisconnected, onError};
    camera_status_t st = ACameraManager_openCamera(mManager, cameraId.c_str(), &devCb, &mDevice);
    if (st != ACAMERA_OK || !mDevice) {
        LOG(ERROR) << "openCamera(" << cameraId << ") failed: " << st;
        stop();
        return false;
    }

    media_status_t ms = AImageReader_newWithUsage(kWidth, kHeight, AIMAGE_FORMAT_YUV_420_888,
                                                  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 2, &mReader);
    if (ms != AMEDIA_OK || !mReader) {
        LOG(ERROR) << "AImageReader_newWithUsage failed: " << ms;
        stop();
        return false;
    }
    AImageReader_ImageListener listener = {this, &FaceCamera::onImage};
    AImageReader_setImageListener(mReader, &listener);
    if (AImageReader_getWindowNativeHandle(mReader, &mReaderWindow) != AMEDIA_OK || !mReaderWindow) {
        LOG(ERROR) << "AImageReader_getWindowNativeHandle failed";
        stop();
        return false;
    }

    ACaptureSessionOutputContainer_create(&mOutputs);
    ACaptureSessionOutput_create(win(mReaderWindow), &mReaderOutput);
    ACaptureSessionOutputContainer_add(mOutputs, mReaderOutput);
    if (preview) {
        ACaptureSessionOutput_create(win(preview), &mPreviewOutput);
        ACaptureSessionOutputContainer_add(mOutputs, mPreviewOutput);
    }

    if (ACameraDevice_createCaptureRequest(mDevice, TEMPLATE_PREVIEW, &mRequest) != ACAMERA_OK) {
        LOG(ERROR) << "createCaptureRequest failed";
        stop();
        return false;
    }
    ACameraOutputTarget_create(win(mReaderWindow), &mReaderTarget);
    ACaptureRequest_addTarget(mRequest, mReaderTarget);
    if (preview) {
        ACameraOutputTarget_create(win(preview), &mPreviewTarget);
        ACaptureRequest_addTarget(mRequest, mPreviewTarget);
    }

    ACameraCaptureSession_stateCallbacks sessCb = {nullptr, onClosed, onReady, onActive};
    st = ACameraDevice_createCaptureSession(mDevice, mOutputs, &sessCb, &mSession);
    if (st != ACAMERA_OK) {
        LOG(ERROR) << "createCaptureSession failed: " << st;
        stop();
        return false;
    }
    st = ACameraCaptureSession_setRepeatingRequest(mSession, nullptr, 1, &mRequest, nullptr);
    if (st != ACAMERA_OK) {
        LOG(ERROR) << "setRepeatingRequest failed: " << st;
        stop();
        return false;
    }
    mRunning = true;
    return true;
}

void FaceCamera::setFrameTap(std::function<void(const uint8_t*)> tap) {
    std::lock_guard<std::mutex> g(mFrameLock);
    mTap = std::move(tap);
}

bool FaceCamera::setAeLock(bool lock) {
    if (!mRequest || !mSession) return false;
    uint8_t v = lock ? 1 : 0;
    if (ACaptureRequest_setEntry_u8(mRequest, ACAMERA_CONTROL_AE_LOCK, 1, &v) != ACAMERA_OK) return false;
    return ACameraCaptureSession_setRepeatingRequest(mSession, nullptr, 1, &mRequest, nullptr) == ACAMERA_OK;
}

void FaceCamera::stop() {
    if (mSession) {
        ACameraCaptureSession_stopRepeating(mSession);
        ACameraCaptureSession_close(mSession);
        mSession = nullptr;
    }
    if (mRequest) {
        if (mReaderTarget) ACaptureRequest_removeTarget(mRequest, mReaderTarget);
        if (mPreviewTarget) ACaptureRequest_removeTarget(mRequest, mPreviewTarget);
        ACaptureRequest_free(mRequest);
        mRequest = nullptr;
    }
    if (mReaderTarget) { ACameraOutputTarget_free(mReaderTarget); mReaderTarget = nullptr; }
    if (mPreviewTarget) { ACameraOutputTarget_free(mPreviewTarget); mPreviewTarget = nullptr; }
    if (mOutputs) {
        if (mReaderOutput) ACaptureSessionOutputContainer_remove(mOutputs, mReaderOutput);
        if (mPreviewOutput) ACaptureSessionOutputContainer_remove(mOutputs, mPreviewOutput);
        ACaptureSessionOutputContainer_free(mOutputs);
        mOutputs = nullptr;
    }
    if (mReaderOutput) { ACaptureSessionOutput_free(mReaderOutput); mReaderOutput = nullptr; }
    if (mPreviewOutput) { ACaptureSessionOutput_free(mPreviewOutput); mPreviewOutput = nullptr; }
    if (mDevice) { ACameraDevice_close(mDevice); mDevice = nullptr; }
    if (mReader) { AImageReader_delete(mReader); mReader = nullptr; mReaderWindow = nullptr; }
    if (mManager) { ACameraManager_delete(mManager); mManager = nullptr; }
    mRunning = false;

    std::lock_guard<std::mutex> g(mFrameLock);
    if (!mFrame.empty()) memset_explicit(mFrame.data(), 0, mFrame.size());
    mFrame.clear();
    mSeq = 0;
}

void FaceCamera::onImage(void* ctx, AImageReader* reader) {
    static_cast<FaceCamera*>(ctx)->handleImage(reader);
}

void FaceCamera::handleImage(AImageReader* reader) {
    AImage* image = nullptr;
    if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK || !image) return;

    int32_t w = 0, h = 0, fmt = 0;
    AImage_getWidth(image, &w);
    AImage_getHeight(image, &h);
    AImage_getFormat(image, &fmt);
    if (w != kWidth || h != kHeight || fmt != AIMAGE_FORMAT_YUV_420_888) {
        LOG(ERROR) << "unexpected image " << w << "x" << h << " fmt " << fmt;
        AImage_delete(image);
        return;
    }

    uint8_t *y = nullptr, *u = nullptr, *v = nullptr;
    int yLen = 0, uLen = 0, vLen = 0, yRow = 0, uvRow = 0, uvPix = 0;
    AImage_getPlaneData(image, 0, &y, &yLen);
    AImage_getPlaneData(image, 1, &u, &uLen);
    AImage_getPlaneData(image, 2, &v, &vLen);
    AImage_getPlaneRowStride(image, 0, &yRow);
    AImage_getPlaneRowStride(image, 1, &uvRow);
    AImage_getPlanePixelStride(image, 1, &uvPix);

    std::lock_guard<std::mutex> g(mFrameLock);
    mFrame.resize(static_cast<size_t>(kWidth) * kHeight * 3 / 2);
    uint8_t* out = mFrame.data();
    for (int r = 0; r < kHeight; r++) memcpy(out + r * kWidth, y + r * yRow, kWidth);
    uint8_t* uvOut = out + kWidth * kHeight;
    for (int r = 0; r < kHeight / 2; r++) {
        for (int c = 0; c < kWidth / 2; c++) {
            uvOut[r * kWidth + 2 * c] = v[r * uvRow + c * uvPix];
            uvOut[r * kWidth + 2 * c + 1] = u[r * uvRow + c * uvPix];
        }
    }
    mSeq++;
    if (mTap) mTap(out);
    AImage_delete(image);
    mFrameCv.notify_all();
}

bool FaceCamera::waitFrame(uint64_t* lastSeq, std::vector<uint8_t>* out, int timeoutMs) {
    std::unique_lock<std::mutex> l(mFrameLock);
    if (!mFrameCv.wait_for(l, std::chrono::milliseconds(timeoutMs),
                           [&] { return mSeq != *lastSeq && !mFrame.empty(); })) {
        return false;
    }
    *lastSeq = mSeq;
    out->assign(mFrame.begin(), mFrame.end());
    return true;
}

}  // namespace x6837::face
