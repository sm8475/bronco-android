#pragma once

// ISensors (AIDL v3) implementation for the bronco SLPI sensors.
// Modelled on hardware/interfaces/sensors/aidl/default (Apache-2.0), reduced
// to non-wake-up sensors over QRTR and the touchscreen's press on the
// fingerprint sensor, which is a wake-up sensor.

#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/sensors/BnSensors.h>
#include <fmq/AidlMessageQueue.h>
#include <fmq/EventFlag.h>

#include <android-base/unique_fd.h>

#include <map>
#include <mutex>
#include <thread>

#include "SscClient.h"
#include "Compass.h"

namespace aidl::android::hardware::sensors {

using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::android::AidlMessageQueue;
using ::android::OK;
using ::android::hardware::EventFlag;

class BroncoSensors : public BnSensors {
  public:
    BroncoSensors();
    ~BroncoSensors() override;

    ::ndk::ScopedAStatus activate(int32_t in_sensorHandle, bool in_enabled) override;
    ::ndk::ScopedAStatus batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                               int64_t in_maxReportLatencyNs) override;
    ::ndk::ScopedAStatus configDirectReport(
            int32_t in_sensorHandle, int32_t in_channelHandle,
            ::aidl::android::hardware::sensors::ISensors::RateLevel in_rate,
            int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus flush(int32_t in_sensorHandle) override;
    ::ndk::ScopedAStatus getSensorsList(
            std::vector<::aidl::android::hardware::sensors::SensorInfo>* _aidl_return) override;
    ::ndk::ScopedAStatus initialize(
            const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
            const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
            const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) override;
    ::ndk::ScopedAStatus injectSensorData(const Event& in_event) override;
    ::ndk::ScopedAStatus registerDirectChannel(
            const ::aidl::android::hardware::sensors::ISensors::SharedMemInfo& in_mem,
            int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus setOperationMode(
            ::aidl::android::hardware::sensors::ISensors::OperationMode in_mode) override;
    ::ndk::ScopedAStatus unregisterDirectChannel(int32_t in_channelHandle) override;

  private:
    // Called from the SscClient reader thread with raw chip-frame samples.
    void onSample(int32_t handle, const SscSample& sample);
    void postEvent(const Event& event, bool wakeup = false);
    // The touchscreen reports a press on the fingerprint sensor while the
    // screen is off. One-shot: the framework arms it again for each press.
    bool armPress(bool enable);
    void watchPress();
    // Keep the phone awake until the framework has taken over a wake-up event.
    void updateWakeLock(int32_t written, int32_t handled);
    void readWakeLockQueue();

    std::map<int32_t, SensorInfo> mInfos;

    std::unique_ptr<AidlMessageQueue<Event, SynchronizedReadWrite>> mEventQueue;
    EventFlag* mEventQueueFlag = nullptr;
    std::shared_ptr<ISensorsCallback> mCallback;
    std::mutex mWriteLock;

    ::android::base::unique_fd mPressEnabled, mPressed;
    std::mutex mPressLock;
    bool mPressArmed = false;
    std::thread mPressThread;

    std::shared_ptr<AidlMessageQueue<int32_t, SynchronizedReadWrite>> mWakeLockQueue;
    std::mutex mWakeLockLock;
    std::thread mWakeLockThread;
    int32_t mWakeUpEvents = 0;
    int64_t mWakeLockEnd = 0;
    bool mHasWakeLock = false;

    Compass mCompass;
    int64_t mLastGesture = 0;  // reader thread only
    SscClient mClient;
    std::thread mConnectThread;
    std::atomic_bool mStop{false};

    std::atomic<ISensors::OperationMode> mMode{ISensors::OperationMode::NORMAL};
};

}  // namespace aidl::android::hardware::sensors
