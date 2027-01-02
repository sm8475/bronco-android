#define LOG_TAG "nfc-bronco"

#include "Nfc.h"

#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/i2c-dev.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <chrono>

namespace aidl::android::hardware::nfc {

using ::android::base::unique_fd;
using namespace std::chrono_literals;

namespace {

constexpr int kI2cAddress = 0x28;
constexpr size_t kHeaderSize = 3;

unique_fd openI2c(const std::string& path) {
    unique_fd fd(::open(path.c_str(), O_RDWR | O_CLOEXEC));
    // Fails with EBUSY while the kernel's own driver holds the chip.
    if (!fd.ok() || ioctl(fd.get(), I2C_SLAVE, kI2cAddress) != 0) return {};
    return fd;
}

// Checks the label, because the numbers of GPIO chips can change and another
// chip has other hardware on the same pins.
unique_fd openGpio(const std::string& path, const std::string& label) {
    unique_fd fd(::open(path.c_str(), O_RDWR | O_CLOEXEC));
    gpiochip_info info{};
    if (!fd.ok() || ioctl(fd.get(), GPIO_GET_CHIPINFO_IOCTL, &info) != 0) return {};
    if (label != info.label) {
        LOG(ERROR) << path << " is " << info.label << ", not " << label;
        return {};
    }
    return fd;
}

unique_fd requestLine(int chip, int pin, uint64_t flags) {
    gpio_v2_line_request request{};
    request.offsets[0] = pin;
    request.num_lines = 1;
    request.config.flags = flags;
    strlcpy(request.consumer, "nfc", sizeof(request.consumer));
    if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request) != 0) return {};
    return unique_fd(request.fd);
}

ndk::ScopedAStatus failed() {
    return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(NfcStatus::FAILED));
}

}  // namespace

bool Chip::init(const std::string& i2cPath, const std::string& gpioPath,
                const std::string& gpioLabel, int enablePin, int irqPin) {
    unique_fd gpio = openGpio(gpioPath, gpioLabel);
    if (!gpio.ok()) {
        PLOG(ERROR) << "cannot use " << gpioPath;
        return false;
    }
    mI2c = openI2c(i2cPath);
    mEnable = requestLine(gpio.get(), enablePin, GPIO_V2_LINE_FLAG_OUTPUT);
    mIrq = requestLine(gpio.get(), irqPin,
                       GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING);
    mStop.reset(eventfd(0, EFD_CLOEXEC));
    if (!mI2c.ok() || !mEnable.ok() || !mIrq.ok() || !mStop.ok()) {
        PLOG(ERROR) << "cannot open the chip";
        return false;
    }
    return true;
}

void Chip::enable(bool on) {
    gpio_v2_line_values values{.bits = on, .mask = 1};
    if (ioctl(mEnable.get(), GPIO_V2_LINE_SET_VALUES_IOCTL, &values) != 0) {
        PLOG(ERROR) << "cannot switch the enable pin";
    }
    // The same wait as in the kernel's nxp-nci driver.
    std::this_thread::sleep_for(15ms);
}

bool Chip::irqHigh() {
    gpio_v2_line_values values{.bits = 0, .mask = 1};
    return ioctl(mIrq.get(), GPIO_V2_LINE_GET_VALUES_IOCTL, &values) == 0 && (values.bits & 1);
}

bool Chip::start(Receiver receiver) {
    stop();
    mReceiver = std::move(receiver);
    enable(true);
    mReader = std::thread(&Chip::readLoop, this);
    return true;
}

void Chip::stop() {
    if (mReader.joinable()) {
        eventfd_write(mStop.get(), 1);
        mReader.join();
        eventfd_t value;
        eventfd_read(mStop.get(), &value);
    }
    enable(false);
}

bool Chip::write(const std::vector<uint8_t>& packet) {
    // The first transfer only wakes the chip when it was in standby.
    for (int attempt = 0; attempt < 3; attempt++) {
        if (TEMP_FAILURE_RETRY(::write(mI2c.get(), packet.data(), packet.size())) ==
            static_cast<ssize_t>(packet.size())) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    PLOG(ERROR) << "write failed";
    return false;
}

bool Chip::readPacket(std::vector<uint8_t>* packet) {
    packet->resize(kHeaderSize);
    if (TEMP_FAILURE_RETRY(read(mI2c.get(), packet->data(), kHeaderSize)) != kHeaderSize) {
        PLOG(ERROR) << "header read failed";
        return false;
    }
    const size_t length = (*packet)[2];
    if (length == 0) return true;
    packet->resize(kHeaderSize + length);
    if (TEMP_FAILURE_RETRY(read(mI2c.get(), packet->data() + kHeaderSize, length)) !=
        static_cast<ssize_t>(length)) {
        PLOG(ERROR) << "body read failed";
        return false;
    }
    return true;
}

void Chip::readLoop() {
    int errors = 0;
    while (true) {
        pollfd fds[] = {{mStop.get(), POLLIN, 0}, {mIrq.get(), POLLIN, 0}};
        // The level decides, the edge only wakes this thread up.
        const bool pending = irqHigh();
        if (poll(fds, 2, pending ? 0 : -1) < 0 && errno != EINTR) return;
        if (fds[0].revents) return;
        if (fds[1].revents) {
            gpio_v2_line_event events[16];
            (void)!read(mIrq.get(), events, sizeof(events));
        }
        if (!irqHigh()) continue;

        std::vector<uint8_t> packet;
        if (readPacket(&packet)) {
            errors = 0;
            mReceiver(packet);
        } else if (++errors == 10) {
            LOG(ERROR) << "giving up, the chip does not answer";
            return;
        } else {
            std::this_thread::sleep_for(10ms);
        }
    }
}

Nfc::Nfc(std::unique_ptr<Chip> chip)
    : mChip(std::move(chip)), mDeath(AIBinder_DeathRecipient_new([](void* cookie) {
          auto* self = static_cast<Nfc*>(cookie);
          std::lock_guard lock(self->mLock);
          LOG(WARNING) << "client died";
          self->mCallback = nullptr;
          self->mChip->stop();
      })) {}

Nfc::~Nfc() {
    std::lock_guard lock(mLock);
    closeLocked();
}

void Nfc::log(const char* direction, const std::vector<uint8_t>& packet) {
    // Payloads can hold tag contents, so only the header is logged.
    if (mVerbose && packet.size() >= kHeaderSize) {
        LOG(INFO) << direction
                  << ::android::base::StringPrintf(" %02x%02x, %d bytes", packet[0], packet[1],
                                                   packet[2]);
    }
}

bool Nfc::startChip() {
    return mChip->start([this, callback = mCallback](const std::vector<uint8_t>& packet) {
        log("<", packet);
        callback->sendData(packet);
    });
}

void Nfc::closeLocked() {
    mChip->stop();
    if (mCallback) {
        AIBinder_unlinkToDeath(mCallback->asBinder().get(), mDeath.get(), this);
        mCallback = nullptr;
    }
}

ndk::ScopedAStatus Nfc::event(NfcEvent event) {
    std::shared_ptr<INfcClientCallback> callback;
    {
        std::lock_guard lock(mLock);
        callback = mCallback;
    }
    if (!callback) return failed();
    callback->sendEvent(event, NfcStatus::OK);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::open(const std::shared_ptr<INfcClientCallback>& callback) {
    if (!callback) return failed();
    {
        std::lock_guard lock(mLock);
        closeLocked();
        mCallback = callback;
        AIBinder_linkToDeath(callback->asBinder().get(), mDeath.get(), this);
        startChip();
    }
    return event(NfcEvent::OPEN_CPLT);
}

ndk::ScopedAStatus Nfc::close(NfcCloseType) {
    std::shared_ptr<INfcClientCallback> callback;
    {
        std::lock_guard lock(mLock);
        if (!mCallback) return failed();
        callback = mCallback;
        closeLocked();
    }
    callback->sendEvent(NfcEvent::CLOSE_CPLT, NfcStatus::OK);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::coreInitialized() {
    return event(NfcEvent::POST_INIT_CPLT);
}

ndk::ScopedAStatus Nfc::factoryReset() {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::getConfig(NfcConfig* config) {
    *config = NfcConfig{};
    config->presenceCheckAlgorithm = PresenceCheckAlgorithm::ISO_DEP_NAK;
    config->maxIsoDepTransceiveLength = 0xFEFF;
    // NXP's numbers for this chip family; -1 means not supported.
    auto& p = config->nfaProprietaryCfg;
    p.protocol18092Active = 0x05;
    p.protocol15693 = 0x06;
    p.protocolMifare = static_cast<int8_t>(0x80);
    p.protocolChineseId = static_cast<int8_t>(0x8b);
    p.protocolBPrime = p.protocolDual = p.protocolKovio = -1;
    p.discoveryPollKovio = p.discoveryPollBPrime = p.discoveryListenBPrime = -1;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::powerCycle() {
    {
        std::lock_guard lock(mLock);
        if (!mCallback) return failed();
        startChip();
    }
    return event(NfcEvent::OPEN_CPLT);
}

ndk::ScopedAStatus Nfc::preDiscover() {
    return event(NfcEvent::PRE_DISCOVER_CPLT);
}

ndk::ScopedAStatus Nfc::write(const std::vector<uint8_t>& data, int32_t* written) {
    *written = 0;
    if (data.size() < kHeaderSize) return ndk::ScopedAStatus::ok();
    log(">", data);

    std::shared_ptr<INfcClientCallback> callback;
    std::vector<uint8_t> answer;
    {
        std::lock_guard lock(mLock);
        if (!mCallback) return failed();
        callback = mCallback;
        // The chip keeps settings across power cycles, and some of them belong to
        // this one phone. Answer such commands here instead of passing them on.
        if (data[0] == 0x20 && data[1] == 0x02) {
            answer = {0x40, 0x02, 2, 0x00 /* OK */, 0};
        } else if (data[0] == 0x2f) {
            answer = {0x4f, data[1], 1, 0x01 /* rejected */};
        } else if (!mChip->write(data)) {
            return ndk::ScopedAStatus::ok();
        }
    }
    *written = data.size();
    if (!answer.empty()) {
        log("(not from the chip) <", answer);
        callback->sendData(answer);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::setEnableVerboseLogging(bool enable) {
    mVerbose = enable;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::isVerboseLoggingEnabled(bool* enabled) {
    *enabled = mVerbose;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Nfc::controlGranted(NfcStatus* status) {
    *status = NfcStatus::OK;
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::nfc
