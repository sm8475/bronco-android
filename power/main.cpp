// Power service of the Motorola ThinkPhone.
// SPDX-License-Identifier: Apache-2.0
//
// Android switches double tap to wake through this service. Nothing else is
// supported, and the service says so: the scheduler and schedutil choose the
// clocks, and Android then leaves out its hints.
#define LOG_TAG "power-bronco"

#include <aidl/android/hardware/power/BnPower.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <vector>

using namespace aidl::android::hardware::power;
using ndk::ScopedAStatus;

namespace {

constexpr char kDoubleTap[] = "/sys/bus/spi/devices/spi0.0/double_tap_wake";

ScopedAStatus unsupported() {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

class Power : public BnPower {
  public:
    ScopedAStatus setMode(Mode type, bool enabled) override {
        if (type != Mode::DOUBLE_TAP_TO_WAKE) return ScopedAStatus::ok();
        const int fd = open(kDoubleTap, O_WRONLY | O_CLOEXEC);
        if (fd < 0 || write(fd, enabled ? "1" : "0", 1) != 1)
            ALOGE("double tap to wake: %s", strerror(errno));
        if (fd >= 0) close(fd);
        return ScopedAStatus::ok();
    }

    ScopedAStatus isModeSupported(Mode type, bool* out) override {
        *out = type == Mode::DOUBLE_TAP_TO_WAKE && access(kDoubleTap, W_OK) == 0;
        return ScopedAStatus::ok();
    }

    ScopedAStatus setBoost(Boost, int32_t) override { return ScopedAStatus::ok(); }

    ScopedAStatus isBoostSupported(Boost, bool* out) override {
        *out = false;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getSupportInfo(SupportInfo* out) override {
        bool doubleTap;
        isModeSupported(Mode::DOUBLE_TAP_TO_WAKE, &doubleTap);
        *out = {};
        if (doubleTap) out->modes = int64_t{1} << static_cast<int>(Mode::DOUBLE_TAP_TO_WAKE);
        return ScopedAStatus::ok();
    }

    ScopedAStatus createHintSession(int32_t, int32_t, const std::vector<int32_t>&, int64_t,
                                    std::shared_ptr<IPowerHintSession>* out) override {
        *out = nullptr;
        return unsupported();
    }

    ScopedAStatus createHintSessionWithConfig(int32_t, int32_t, const std::vector<int32_t>&,
                                              int64_t, SessionTag, SessionConfig*,
                                              std::shared_ptr<IPowerHintSession>* out) override {
        *out = nullptr;
        return unsupported();
    }

    ScopedAStatus getHintSessionPreferredRate(int64_t*) override { return unsupported(); }
    ScopedAStatus getSessionChannel(int32_t, int32_t, ChannelConfig*) override {
        return unsupported();
    }
    ScopedAStatus closeSessionChannel(int32_t, int32_t) override { return ScopedAStatus::ok(); }
    ScopedAStatus getCpuHeadroom(const CpuHeadroomParams&, CpuHeadroomResult*) override {
        return unsupported();
    }
    ScopedAStatus getGpuHeadroom(const GpuHeadroomParams&, GpuHeadroomResult*) override {
        return unsupported();
    }
    ScopedAStatus sendCompositionData(const std::vector<CompositionData>&) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus sendCompositionUpdate(const CompositionUpdate&) override {
        return ScopedAStatus::ok();
    }
};

}  // namespace

int main() {
    auto service = ndk::SharedRefBase::make<Power>();
    const std::string name = std::string(IPower::descriptor) + "/default";
    LOG_ALWAYS_FATAL_IF(AServiceManager_addService(service->asBinder().get(), name.c_str()) !=
                                STATUS_OK, "cannot register %s", name.c_str());
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    ABinderProcess_joinThreadPool();
    return 1;
}
