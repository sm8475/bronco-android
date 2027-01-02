// SPDX-License-Identifier: Apache-2.0
//
// Gatekeeper (PIN check) for the secure world of Qualcomm phones.
//
// The stock library has the HIDL interface of Android 8. This service loads it
// into its own process, so no HIDL service manager is needed, and offers the
// AIDL interface that current Android asks for.
//
// Deleting users stays unimplemented, as in AOSP's own service: the kernel
// refuses these commands.

#include <aidl/android/hardware/gatekeeper/BnGatekeeper.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/hardware/gatekeeper/1.0/IGatekeeper.h>
#include <dlfcn.h>
#include <endian.h>
#include <hardware/hw_auth_token.h>
#include <log/log.h>
#include <sys/system_properties.h>

#include <cstring>

namespace hidl = android::hardware::gatekeeper::V1_0;
using namespace aidl::android::hardware::gatekeeper;
using aidl::android::hardware::security::keymint::HardwareAuthenticatorType;
using android::hardware::hidl_vec;
using ndk::ScopedAStatus;

namespace {

constexpr char kLibrary[] = "/vendor/lib64/hw/android.hardware.gatekeeper@1.0-impl-qti.so";

// Start of the password handle: a version byte, then the secure user ID.
constexpr size_t kSidOffset = 1;

hidl_vec<uint8_t> view(const std::vector<uint8_t>& v) {
    hidl_vec<uint8_t> out;
    out.setToExternal(const_cast<uint8_t*>(v.data()), v.size());
    return out;
}

ScopedAStatus error(int32_t code) {
    return ScopedAStatus::fromServiceSpecificError(code);
}

class Gatekeeper : public BnGatekeeper {
  public:
    explicit Gatekeeper(android::sp<hidl::IGatekeeper> stock) : stock_(std::move(stock)) {}

    ScopedAStatus enroll(int32_t uid, const std::vector<uint8_t>& currentHandle,
                         const std::vector<uint8_t>& currentPassword,
                         const std::vector<uint8_t>& desiredPassword,
                         GatekeeperEnrollResponse* rsp) override {
        if (desiredPassword.empty()) return error(ERROR_GENERAL_FAILURE);

        auto status = error(ERROR_GENERAL_FAILURE);
        auto ret = stock_->enroll(uid, view(currentHandle), view(currentPassword),
                                  view(desiredPassword), [&](const auto& r) {
            if (r.code == hidl::GatekeeperStatusCode::ERROR_RETRY_TIMEOUT) {
                *rsp = {ERROR_RETRY_TIMEOUT, static_cast<int32_t>(r.timeout), 0, {}};
            } else if (r.code >= hidl::GatekeeperStatusCode::STATUS_OK &&
                       r.data.size() >= kSidOffset + sizeof(int64_t)) {
                int64_t sid;
                memcpy(&sid, r.data.data() + kSidOffset, sizeof(sid));
                *rsp = {STATUS_OK, 0, sid, {r.data.begin(), r.data.end()}};
            } else {
                ALOGE("enroll failed: %d", static_cast<int>(r.code));
                return;
            }
            status = ScopedAStatus::ok();
        });
        if (!ret.isOk()) ALOGE("enroll: no answer");
        return status;
    }

    ScopedAStatus verify(int32_t uid, int64_t challenge, const std::vector<uint8_t>& handle,
                         const std::vector<uint8_t>& password,
                         GatekeeperVerifyResponse* rsp) override {
        if (handle.empty()) return error(ERROR_GENERAL_FAILURE);

        auto status = error(ERROR_GENERAL_FAILURE);
        auto ret = stock_->verify(uid, challenge, view(handle), view(password),
                                  [&](const auto& r) {
            if (r.code == hidl::GatekeeperStatusCode::ERROR_RETRY_TIMEOUT) {
                *rsp = {ERROR_RETRY_TIMEOUT, static_cast<int32_t>(r.timeout), {}};
            } else if (r.code >= hidl::GatekeeperStatusCode::STATUS_OK &&
                       r.data.size() == sizeof(hw_auth_token_t)) {
                hw_auth_token_t t;
                memcpy(&t, r.data.data(), sizeof(t));
                const bool again = r.code == hidl::GatekeeperStatusCode::STATUS_REENROLL;
                *rsp = {STATUS_OK, 0, {}};
                if (again) rsp->statusCode = STATUS_REENROLL;
                auto& out = rsp->hardwareAuthToken;
                out.challenge = t.challenge;
                out.userId = t.user_id;
                out.authenticatorId = t.authenticator_id;
                out.authenticatorType =
                        static_cast<HardwareAuthenticatorType>(be32toh(t.authenticator_type));
                out.timestamp.milliSeconds = be64toh(t.timestamp);
                out.mac.assign(std::begin(t.hmac), std::end(t.hmac));
            } else {
                // Also a wrong PIN.
                ALOGE("verify failed: %d", static_cast<int>(r.code));
                return;
            }
            status = ScopedAStatus::ok();
        });
        if (!ret.isOk()) ALOGE("verify: no answer");
        return status;
    }

    ScopedAStatus deleteUser(int32_t) override { return error(ERROR_NOT_IMPLEMENTED); }
    ScopedAStatus deleteAllUsers() override { return error(ERROR_NOT_IMPLEMENTED); }

  private:
    android::sp<hidl::IGatekeeper> stock_;
};

}  // namespace

int main(int argc, char** argv) {
    // The separate secure processor is not running; without this the library
    // waits for it.
    __system_property_set("vendor.gatekeeper.disable_spu", "true");

    void* lib = dlopen(argc > 1 ? argv[1] : kLibrary, RTLD_NOW);
    LOG_ALWAYS_FATAL_IF(!lib, "%s", dlerror());
    auto fetch = reinterpret_cast<hidl::IGatekeeper* (*)(const char*)>(
            dlsym(lib, "HIDL_FETCH_IGatekeeper"));
    LOG_ALWAYS_FATAL_IF(!fetch, "%s", dlerror());
    android::sp<hidl::IGatekeeper> stock = fetch("default");
    LOG_ALWAYS_FATAL_IF(!stock, "the secure world does not answer");

    auto service = ndk::SharedRefBase::make<Gatekeeper>(stock);
    const std::string name = std::string(IGatekeeper::descriptor) + "/default";
    LOG_ALWAYS_FATAL_IF(AServiceManager_addService(service->asBinder().get(), name.c_str()) !=
                                STATUS_OK, "cannot register %s", name.c_str());
    // One thread: the library is not known to be safe for more.
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    ABinderProcess_joinThreadPool();
    return 1;
}
