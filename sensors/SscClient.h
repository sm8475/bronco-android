#pragma once

// Small client for the sensor processor (SLPI). It offers QMI service 0x190 over QRTR; requests
// and samples are protobuf messages inside control message 0x20 and reports 0x21 and 0x22.
// The numbers come from the protocol reference of libssc (codeberg.org/DylanVanAssche/libssc).

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::sensors {

// One decoded sample in the chip's own axis frame. The HAL applies the
// mount matrix; the client does not transform axes.
struct SscSample {
    // ACCELEROMETER: x/y/z in m/s^2. LIGHT: lux in x. PROXIMITY: cm in x.
    // GYRO: rad/s. MAG: microtesla. FLAT_UP, FLAT_DOWN, STOWED: 0 or 1 in x.
    float x = 0, y = 0, z = 0;
    int32_t accuracy = 0;
};

class SscClient {
  public:
    // handle values match the SensorInfo handles in Sensors.cpp.
    enum Handle : int32_t {
        ACCEL = 1,
        LIGHT = 2,
        PROXIMITY = 3,
        GYRO = 4,
        MAG = 5,
        // Motorola's gestures. The first three report a state.
        FLAT_UP = 6,
        FLAT_DOWN = 7,
        STOWED = 8,
        CHOP = 9,
        TWIST = 10,
    };

    using SampleCallback = std::function<void(int32_t handle, const SscSample&)>;

    SscClient() = default;
    ~SscClient();

    void setCallback(SampleCallback cb) { mCallback = std::move(cb); }

    // Blocks until the SSC QMI service is found on QRTR and the requested
    // sensors are discovered, or until stop() is called. Run on its own
    // thread: the SLPI can take over 20 s after boot.
    void connect();
    void stop();

    bool enable(int32_t handle, bool on);
    bool isEnabled(int32_t handle);
    bool setRate(int32_t handle, int64_t periodNs);

  private:
    struct Sensor {
        std::string dataType;
        uint64_t uidHigh = 0, uidLow = 0;
        bool discovered = false;
        bool enabled = false;
        float sampleRateHz = 50;
    };

    bool lookupService(uint32_t service, uint32_t* node, uint32_t* port);
    bool sendRequest(uint64_t uidHigh, uint64_t uidLow, uint32_t msgId,
                     const std::vector<uint8_t>& innerMsg);
    bool discover(Sensor& sensor);
    bool sendEnable(int32_t handle, const Sensor& sensor);
    bool readAttributes(Sensor& sensor);
    void readerLoop();
    void handleIndication(const uint8_t* data, size_t len);

    int mFd = -1;
    uint32_t mNode = 0, mPort = 0;  // SSC service endpoint
    std::map<int32_t, Sensor> mSensors{
            {ACCEL, {.dataType = "accel"}},
            {GYRO, {.dataType = "gyro"}},
            {MAG, {.dataType = "mag"}},
            {LIGHT, {.dataType = "ambient_light"}},
            {PROXIMITY, {.dataType = "proximity"}},
            {FLAT_UP, {.dataType = "mot_flatup"}},
            {FLAT_DOWN, {.dataType = "mot_flatdown"}},
            {STOWED, {.dataType = "mot_stowed"}},
            {CHOP, {.dataType = "mot_chopchop"}},
            {TWIST, {.dataType = "mot_camgest"}},
    };
    std::mutex mLock;
    std::atomic_bool mStop{false};
    std::thread mReader;
    SampleCallback mCallback;
    std::atomic<uint16_t> mTxn{1};
};

}  // namespace aidl::android::hardware::sensors
