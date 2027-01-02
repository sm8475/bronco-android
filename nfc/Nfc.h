#pragma once

#include <aidl/android/hardware/nfc/BnNfc.h>
#include <android-base/thread_annotations.h>
#include <android-base/unique_fd.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::nfc {

// The chip sits alone on an I2C bus. An enable pin powers it, an interrupt pin
// is high while it has a message.
class Chip {
  public:
    using Receiver = std::function<void(const std::vector<uint8_t>&)>;

    bool init(const std::string& i2cPath, const std::string& gpioPath,
              const std::string& gpioLabel, int enablePin, int irqPin);
    bool start(Receiver receiver);
    void stop();
    bool write(const std::vector<uint8_t>& packet);

  private:
    void readLoop();
    bool readPacket(std::vector<uint8_t>* packet);
    bool irqHigh();
    void enable(bool on);

    ::android::base::unique_fd mI2c, mEnable, mIrq, mStop;
    Receiver mReceiver;
    std::thread mReader;
};

class Nfc : public BnNfc {
  public:
    explicit Nfc(std::unique_ptr<Chip> chip);
    ~Nfc();

    ndk::ScopedAStatus open(const std::shared_ptr<INfcClientCallback>& callback) override;
    ndk::ScopedAStatus close(NfcCloseType type) override;
    ndk::ScopedAStatus coreInitialized() override;
    ndk::ScopedAStatus factoryReset() override;
    ndk::ScopedAStatus getConfig(NfcConfig* config) override;
    ndk::ScopedAStatus powerCycle() override;
    ndk::ScopedAStatus preDiscover() override;
    ndk::ScopedAStatus write(const std::vector<uint8_t>& data, int32_t* written) override;
    ndk::ScopedAStatus setEnableVerboseLogging(bool enable) override;
    ndk::ScopedAStatus isVerboseLoggingEnabled(bool* enabled) override;
    ndk::ScopedAStatus controlGranted(NfcStatus* status) override;

  private:
    bool startChip() REQUIRES(mLock);
    void closeLocked() REQUIRES(mLock);
    ndk::ScopedAStatus event(NfcEvent event);
    void log(const char* direction, const std::vector<uint8_t>& packet);

    std::mutex mLock;
    const std::unique_ptr<Chip> mChip;
    std::shared_ptr<INfcClientCallback> mCallback GUARDED_BY(mLock);
    ndk::ScopedAIBinder_DeathRecipient mDeath;
    std::atomic<bool> mVerbose = false;
};

}  // namespace aidl::android::hardware::nfc
