#include "Sensors.h"

#include <fcntl.h>
#include <hardware_legacy/power.h>
#include <log/log.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>

using ::ndk::ScopedAStatus;

namespace aidl::android::hardware::sensors {

namespace {

// Handles are stable for the lifetime of the boot (ISensors contract).
constexpr int32_t kHandleAccel = SscClient::ACCEL;
constexpr int32_t kHandleLight = SscClient::LIGHT;
constexpr int32_t kHandleProximity = SscClient::PROXIMITY;
constexpr int32_t kHandlePress = 100;

// Type and name are what LineageOS' settings for this phone ask for.
constexpr SensorType kTypePress =
        static_cast<SensorType>(static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 102);
constexpr const char* kTypePressName = "org.lineageos.sensor.udfps";
// Motorola's sensors, with the types that MotoActions and Android's camera gesture look for.
struct MotoSensor {
    int32_t handle;
    int32_t type;  // from DEVICE_PRIVATE_BASE
    const char* name;
    const char* typeName;
    bool state;  // a state, or something that happened
};
constexpr MotoSensor kMotoSensors[] = {
        {SscClient::FLAT_UP, 1, "Flat Up", "com.motorola.sensor.flat_up", true},
        {SscClient::FLAT_DOWN, 2, "Flat Down", "com.motorola.sensor.flat_down", true},
        {SscClient::STOWED, 3, "Stowed", "com.motorola.sensor.stowed", true},
        {SscClient::TWIST, 4, "Camera Gesture", "com.motorola.sensor.camera_activate", false},
        {SscClient::CHOP, 10, "ChopChop", "com.motorola.sensor.chopchop", false},
};
// One long shake is reported several times.
constexpr int64_t kGesturePauseNs = 1500 * 1000 * 1000LL;

constexpr const char* kTouchscreen = "/sys/bus/spi/devices/spi0.0/";
constexpr const char* kWakeLockName = "bronco_sensors";

// Mount matrix, chip frame -> Android device frame. The chip axes already match
// Android: with the stock .orient (x=-x, y=-y), which postmarketOS needs because
// iio-sensor-proxy expects the opposite sign, the phone held upright was
// reported as upside down and landscape was mirrored.
constexpr float kMountMatrix[3][3] = {
        {1.f, 0.f, 0.f},
        {0.f, 1.f, 0.f},
        {0.f, 0.f, 1.f},
};

// What Android is told about the sensors. The list must be complete at the first call, but the
// SLPI can take 20 s to answer, so these are fixed. They are typical values for these parts and
// were not compared with what the SLPI reports.
constexpr float kAccelMaxRange = 156.96f;   // m/s^2 (16 g full scale)
constexpr float kAccelResolution = 0.0049f;  // m/s^2
constexpr float kAccelPower = 0.13f;         // mA
constexpr int32_t kAccelMinDelayUs = 5000;   // 200 Hz ceiling

constexpr float kLightMaxRange = 10240.0f;   // lux
constexpr float kLightResolution = 1.0f;     // lux
constexpr float kLightPower = 0.75f;         // mA

constexpr float kProximityMaxRange = 5.0f;   // cm
constexpr float kProximityPower = 0.75f;     // mA

int64_t bootTimeNs() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

SensorInfo makeInfo(int32_t handle, const char* name, const char* vendor, SensorType type,
                    float maxRange, float resolution, float power, int32_t minDelayUs,
                    bool onChange) {
    SensorInfo info;
    info.sensorHandle = handle;
    info.name = name;
    info.vendor = vendor;
    info.version = 1;
    info.type = type;
    info.maxRange = maxRange;
    info.resolution = resolution;
    info.power = power;
    info.minDelayUs = minDelayUs;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelayUs = 10 * 1000 * 1000;
    // On-change sensors report minDelayUs == 0.
    info.flags = onChange ? SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE
                          : SensorInfo::SENSOR_FLAG_BITS_CONTINUOUS_MODE;
    return info;
}

}  // namespace

BroncoSensors::BroncoSensors() {
    mInfos.emplace(kHandleAccel,
                   makeInfo(kHandleAccel, "ICM-4x6xx Accelerometer", "InvenSense",
                            SensorType::ACCELEROMETER, kAccelMaxRange, kAccelResolution,
                            kAccelPower, kAccelMinDelayUs, false));
    mInfos.emplace(SscClient::GYRO,
                   makeInfo(SscClient::GYRO, "ICM-4x6xx Gyroscope", "InvenSense",
                            SensorType::GYROSCOPE, 34.9066f, 0.0010653f, 1.f, 10000, false));
    mInfos.emplace(SscClient::MAG,
                   makeInfo(SscClient::MAG, "QMC6308 Magnetic Field", "QST",
                            SensorType::MAGNETIC_FIELD, 800.f, 0.1f, 1.f, 20000, false));
    mInfos.emplace(kHandleLight,
                   makeInfo(kHandleLight, "STK3ACx Light", "Sensortek", SensorType::LIGHT,
                            kLightMaxRange, kLightResolution, kLightPower, 0, true));
    mInfos.emplace(kHandleProximity,
                   makeInfo(kHandleProximity, "STK3ACx Proximity", "Sensortek",
                            SensorType::PROXIMITY, kProximityMaxRange, kProximityMaxRange,
                            kProximityPower, 0, true));
    mInfos[kHandleProximity].flags |= SensorInfo::SENSOR_FLAG_BITS_WAKE_UP;
    for (const auto& moto : kMotoSensors) {
        const auto type = static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + moto.type;
        SensorInfo info = makeInfo(moto.handle, moto.name, "Motorola",
                                   static_cast<SensorType>(type), 1.f, 1.f, 0.1f, 0, true);
        info.typeAsString = moto.typeName;
        info.flags = SensorInfo::SENSOR_FLAG_BITS_WAKE_UP |
                     (moto.state ? SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE
                                 : SensorInfo::SENSOR_FLAG_BITS_SPECIAL_REPORTING_MODE);
        mInfos.emplace(moto.handle, info);
    }
    const std::string touchscreen = kTouchscreen;
    mPressEnabled.reset(open((touchscreen + "udfps_enabled").c_str(), O_WRONLY | O_CLOEXEC));
    mPressed.reset(open((touchscreen + "udfps_pressed").c_str(), O_RDONLY | O_CLOEXEC));
    if (mPressEnabled.ok() && mPressed.ok()) {
        SensorInfo info = makeInfo(kHandlePress, "Fingerprint press", "Goodix", kTypePress, 1.f,
                                   1.f, 0.f, -1, false);
        info.typeAsString = kTypePressName;
        info.maxDelayUs = 0;
        info.flags = SensorInfo::SENSOR_FLAG_BITS_ONE_SHOT_MODE |
                     SensorInfo::SENSOR_FLAG_BITS_WAKE_UP;
        mInfos.emplace(kHandlePress, info);
        mPressThread = std::thread([this] { watchPress(); });
    } else {
        ALOGI("sensors: the touchscreen does not report presses");
    }

    mClient.setCallback([this](int32_t handle, const SscSample& sample) {
        onSample(handle, sample);
    });
    // The SLPI publishes the SSC service only after hexagonrpcd attaches
    // and can take over 20 s; connect on a background thread so
    // getSensorsList() answers immediately.
    mConnectThread = std::thread([this] { mClient.connect(); });
}

BroncoSensors::~BroncoSensors() {
    mStop = true;
    mClient.stop();
    if (mConnectThread.joinable()) mConnectThread.join();
    if (mPressThread.joinable()) mPressThread.join();
    if (mWakeLockThread.joinable()) mWakeLockThread.join();
    if (mEventQueueFlag != nullptr) {
        EventFlag::deleteEventFlag(&mEventQueueFlag);
    }
}

ScopedAStatus BroncoSensors::getSensorsList(std::vector<SensorInfo>* _aidl_return) {
    for (const auto& [handle, info] : mInfos) {
        _aidl_return->push_back(info);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus BroncoSensors::initialize(
        const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
        const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
        const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) {
    std::lock_guard<std::mutex> lock(mWriteLock);
    mCallback = in_sensorsCallback;
    mEventQueue = std::make_unique<AidlMessageQueue<Event, SynchronizedReadWrite>>(
            in_eventQueueDescriptor, true /* resetPointers */);
    if (mEventQueueFlag != nullptr) {
        EventFlag::deleteEventFlag(&mEventQueueFlag);
    }
    if (EventFlag::createEventFlag(mEventQueue->getEventFlagWord(), &mEventQueueFlag) != OK) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    {
        std::lock_guard<std::mutex> wakeLock(mWakeLockLock);
        mWakeLockQueue = std::make_shared<AidlMessageQueue<int32_t, SynchronizedReadWrite>>(
                in_wakeLockDescriptor, true /* resetPointers */);
        // Events of a framework that is gone are never confirmed.
        mWakeUpEvents = 0;
    }
    if (!mWakeLockThread.joinable()) {
        mWakeLockThread = std::thread([this] { readWakeLockQueue(); });
    }
    // The framework starts with all sensors off.
    if (mInfos.count(kHandlePress)) armPress(false);
    if (!mCallback || !mEventQueue || mEventQueueFlag == nullptr) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus BroncoSensors::activate(int32_t in_sensorHandle, bool in_enabled) {
    auto it = mInfos.find(in_sensorHandle);
    if (it == mInfos.end()) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (in_sensorHandle == kHandlePress) {
        return armPress(in_enabled) ? ScopedAStatus::ok()
                                    : ScopedAStatus::fromServiceSpecificError(ERROR_BAD_VALUE);
    }
    if (!mClient.enable(in_sensorHandle, in_enabled)) {
        ALOGW("sensors: SSC enable(%d, %d) failed (SLPI ready?)", in_sensorHandle, in_enabled);
        return ScopedAStatus::fromServiceSpecificError(ERROR_BAD_VALUE);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus BroncoSensors::batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                                   int64_t in_maxReportLatencyNs) {
    auto it = mInfos.find(in_sensorHandle);
    if (it == mInfos.end()) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    // Only continuous sensors have a period. The modes are numbers, not single bits.
    if (it->second.flags & SensorInfo::SENSOR_FLAG_BITS_MASK_REPORTING_MODE) {
        return ScopedAStatus::ok();
    }
    int64_t periodNs = in_samplingPeriodNs;
    if (periodNs < (int64_t)it->second.minDelayUs * 1000LL) {
        periodNs = (int64_t)it->second.minDelayUs * 1000LL;
    } else if (periodNs > (int64_t)it->second.maxDelayUs * 1000LL) {
        periodNs = (int64_t)it->second.maxDelayUs * 1000LL;
    }
    // No batching FIFO: maxReportLatencyNs is accepted and ignored.
    (void)in_maxReportLatencyNs;
    if (!mClient.setRate(in_sensorHandle, periodNs)) {
        return ScopedAStatus::fromServiceSpecificError(ERROR_BAD_VALUE);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus BroncoSensors::flush(int32_t in_sensorHandle) {
    auto it = mInfos.find(in_sensorHandle);
    if (it == mInfos.end()) {
        return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    // One-shot sensors have nothing to flush.
    if (in_sensorHandle == kHandlePress || !mClient.isEnabled(in_sensorHandle)) {
        return ScopedAStatus::fromServiceSpecificError(ERROR_BAD_VALUE);
    }
    Event event;
    event.timestamp = bootTimeNs();
    event.sensorHandle = in_sensorHandle;
    event.sensorType = SensorType::META_DATA;
    event.payload.set<Event::EventPayload::Tag::meta>(Event::EventPayload::MetaData{
            .what = Event::EventPayload::MetaData::MetaDataEventType::META_DATA_FLUSH_COMPLETE,
    });
    postEvent(event, it->second.flags & SensorInfo::SENSOR_FLAG_BITS_WAKE_UP);
    return ScopedAStatus::ok();
}

ScopedAStatus BroncoSensors::configDirectReport(
        int32_t /*in_sensorHandle*/, int32_t /*in_channelHandle*/,
        ISensors::RateLevel /*in_rate*/, int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus BroncoSensors::registerDirectChannel(
        const ISensors::SharedMemInfo& /*in_mem*/, int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus BroncoSensors::unregisterDirectChannel(int32_t /*in_channelHandle*/) {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus BroncoSensors::injectSensorData(const Event& /*in_event*/) {
    // No sensor carries SENSOR_FLAG_BITS_DATA_INJECTION.
    return ScopedAStatus::fromServiceSpecificError(ERROR_BAD_VALUE);
}

ScopedAStatus BroncoSensors::setOperationMode(ISensors::OperationMode in_mode) {
    mMode = in_mode;
    return ScopedAStatus::ok();
}

void BroncoSensors::onSample(int32_t handle, const SscSample& sample) {
    if (mMode != ISensors::OperationMode::NORMAL) return;

    Event event;
    event.timestamp = bootTimeNs();  // AP receipt time; DSP timebase unmapped
    event.sensorHandle = handle;

    auto it = mInfos.find(handle);
    if (it == mInfos.end()) return;
    event.sensorType = it->second.type;

    if (handle == kHandleAccel) {
        // Apply the mount matrix: device = M * chip.
        float cx = sample.x, cy = sample.y, cz = sample.z;
        Event::EventPayload::Vec3 vec{
                .x = kMountMatrix[0][0] * cx + kMountMatrix[0][1] * cy + kMountMatrix[0][2] * cz,
                .y = kMountMatrix[1][0] * cx + kMountMatrix[1][1] * cy + kMountMatrix[1][2] * cz,
                .z = kMountMatrix[2][0] * cx + kMountMatrix[2][1] * cy + kMountMatrix[2][2] * cz,
                .status = SensorStatus::ACCURACY_HIGH,
        };
        event.payload.set<Event::EventPayload::Tag::vec3>(vec);
    } else if (handle == SscClient::GYRO || handle == SscClient::MAG) {
        Compass::Point field{sample.x, sample.y, sample.z};
        auto status = static_cast<SensorStatus>(std::clamp(sample.accuracy, 0, 3));
        if (handle == SscClient::MAG) {
            status = mCompass.correct(field) ? SensorStatus::ACCURACY_LOW
                                             : SensorStatus::UNRELIABLE;
        }
        Event::EventPayload::Vec3 vec{
                .x = field[0], .y = field[1], .z = field[2], .status = status,
        };
        event.payload.set<Event::EventPayload::Tag::vec3>(vec);
    } else if (handle == kHandleLight) {
        event.payload.set<Event::EventPayload::Tag::scalar>(sample.x);
    } else if (handle == kHandleProximity) {
        // Only near or far: 0 cm or maxRange. The unit of the measured distance is unknown.
        float distance = sample.accuracy != 0 ? 0.0f : it->second.maxRange;
        event.payload.set<Event::EventPayload::Tag::scalar>(distance);
    } else {
        Event::EventPayload::Data data{};
        if (handle == SscClient::CHOP || handle == SscClient::TWIST) {
            if (event.timestamp - mLastGesture < kGesturePauseNs) return;
            mLastGesture = event.timestamp;
            data.values[0] = 1;
        } else {
            data.values[0] = sample.x;
        }
        event.payload.set<Event::EventPayload::Tag::data>(data);
    }
    postEvent(event, it->second.flags & SensorInfo::SENSOR_FLAG_BITS_WAKE_UP);
}

bool BroncoSensors::armPress(bool enable) {
    std::lock_guard<std::mutex> lock(mPressLock);
    if (pwrite(mPressEnabled.get(), enable ? "1" : "0", 1, 0) != 1) {
        ALOGE("sensors: the touchscreen refuses the press gesture: %s", strerror(errno));
        return false;
    }
    mPressArmed = enable;
    return true;
}

void BroncoSensors::watchPress() {
    char value = '0';
    pread(mPressed.get(), &value, 1, 0);
    while (!mStop) {
        struct pollfd wait{.fd = mPressed.get(), .events = POLLPRI | POLLERR};
        if (poll(&wait, 1, 1000 * 60) <= 0) continue;
        if (pread(mPressed.get(), &value, 1, 0) != 1 || value != '1') continue;
        {
            std::lock_guard<std::mutex> lock(mPressLock);
            if (!mPressArmed) continue;
            // One-shot: off by itself. The gesture stays on in the chip until
            // the framework switches the sensor off or on.
            mPressArmed = false;
        }
        Event event;
        event.timestamp = bootTimeNs();
        event.sensorHandle = kHandlePress;
        event.sensorType = kTypePress;
        // Two zeros, no position: SystemUI then uses the sensor's own place.
        event.payload.set<Event::EventPayload::Tag::data>(Event::EventPayload::Data{});
        postEvent(event, true /* wakeup */);
    }
}

void BroncoSensors::updateWakeLock(int32_t written, int32_t handled) {
    std::lock_guard<std::mutex> lock(mWakeLockLock);
    const int64_t now = bootTimeNs();
    mWakeUpEvents = std::max(0, mWakeUpEvents + written - handled);
    if (written > 0) mWakeLockEnd = now + BnSensors::WAKE_LOCK_TIMEOUT_SECONDS * 1000000000LL;
    if (mHasWakeLock && now > mWakeLockEnd) mWakeUpEvents = 0;
    if (!mHasWakeLock && mWakeUpEvents > 0) {
        mHasWakeLock = acquire_wake_lock(PARTIAL_WAKE_LOCK, kWakeLockName) == 0;
    } else if (mHasWakeLock && mWakeUpEvents == 0) {
        mHasWakeLock = release_wake_lock(kWakeLockName) != 0;
    }
}

void BroncoSensors::readWakeLockQueue() {
    while (!mStop) {
        std::shared_ptr<AidlMessageQueue<int32_t, SynchronizedReadWrite>> queue;
        {
            std::lock_guard<std::mutex> lock(mWakeLockLock);
            queue = mWakeLockQueue;
        }
        int32_t handled = 0;
        if (!queue->readBlocking(&handled, 1, 0,
                                 BnSensors::WAKE_LOCK_QUEUE_FLAG_BITS_DATA_WRITTEN,
                                 500 * 1000 * 1000 /* ns */)) {
            handled = 0;
        }
        updateWakeLock(0, handled);
    }
}

void BroncoSensors::postEvent(const Event& event, bool wakeup) {
    std::lock_guard<std::mutex> lock(mWriteLock);
    if (mEventQueue == nullptr || mEventQueueFlag == nullptr) return;
    if (mEventQueue->write(&event, 1)) {
        if (wakeup) updateWakeLock(1, 0);
        mEventQueueFlag->wake(BnSensors::EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS);
    }
}

}  // namespace aidl::android::hardware::sensors
