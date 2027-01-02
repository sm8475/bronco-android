#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "Nfc.h"

using aidl::android::hardware::nfc::Chip;
using aidl::android::hardware::nfc::Nfc;

int main(int argc, char** argv) {
    android::base::InitLogging(argv, android::base::LogdLogger());
    int enablePin, irqPin;
    if (argc != 6 || !android::base::ParseInt(argv[4], &enablePin, 0) ||
        !android::base::ParseInt(argv[5], &irqPin, 0)) {
        LOG(ERROR) << "usage: " << argv[0] << " I2C_DEVICE GPIO_DEVICE GPIO_LABEL ENABLE_PIN IRQ_PIN";
        return 1;
    }
    auto chip = std::make_unique<Chip>();
    if (!chip->init(argv[1], argv[2], argv[3], enablePin, irqPin)) return 1;

    ABinderProcess_setThreadPoolMaxThreadCount(1);
    auto nfc = ndk::SharedRefBase::make<Nfc>(std::move(chip));
    const std::string name = std::string(Nfc::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(nfc->asBinder().get(), name.c_str()), STATUS_OK);
    ABinderProcess_joinThreadPool();
    return 1;
}
