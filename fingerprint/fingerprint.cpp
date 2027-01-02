// SPDX-License-Identifier: Apache-2.0
//
// Fingerprint reader under the display of the Motorola ThinkPhone (Egis ET528).
//
// The sensor belongs to the secure world. Its trusted app is driven by the
// vendor's library libRbsFlow.so from the phone's own firmware. The stock
// service around that library speaks HIDL, which current Android has no service
// manager for. This service uses the library directly and offers the AIDL
// interface. No vendor code is in here.
//
// Prints stay in the secure world: Linux only keeps files the app encrypted.

#define LOG_TAG "fingerprint-bronco"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <dlfcn.h>
#include <endian.h>
#include <fcntl.h>
#include <hardware/hw_auth_token.h>
#include <log/log.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "files.h"

// Version 5 has newer forms of some calls. The old ones do the same and also
// work with older systems.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

using namespace aidl::android::hardware::biometrics::fingerprint;
namespace common = aidl::android::hardware::biometrics::common;
namespace keymaster = aidl::android::hardware::keymaster;
using ndk::ScopedAStatus;
using namespace std::chrono_literals;

namespace {

constexpr int kSensorId = 0;
constexpr int kMaxPrints = 5;  // the size of the library's list
constexpr int kEnrollTimeoutSec = 60;

// Center and radius in pixels, from Motorola's config_udfps_sensor_props.
constexpr int kSensorX = 540, kSensorY = 2167, kSensorRadius = 91;

constexpr int kFailsPerPause = 5, kFailsUntilPin = 20;
constexpr auto kPause = 30s;

// The app has this name built in: prints of all users are kept here.
constexpr char kFiles[] = "/data/vendor_de/0/fpdata";
// init copies the sensor's factory calibration from persist to here.
constexpr char kCalibration[] = "/mnt/vendor/fingerprint";
constexpr char kCalibrationReady[] = "vendor.fingerprint.calibration";
constexpr char kLightNode[] = "/sys/bus/mipi-dsi/devices/ae94000.dsi.0/finger_light";
constexpr char kBatteryTemp[] = "/sys/class/power_supply/qcom-battmgr-bat/temp";

std::string userFolder(int user) {
    return "/data/vendor_de/" + std::to_string(user) + "/fpdata";
}

// Requests to libRbsFlow besides its named functions
constexpr int kExtraTouch = 7, kExtraEnrollTimeout = 8;
constexpr int32_t kTouchDown = 101, kTouchUp = 102, kUnlockType = 3;

// What the library reports
enum Event {
    kEnrollFailed = 1001,
    kEnrollOkLegacy = 1002,
    kEnrollCanceled = 1003,
    kImageSlow = 1004,
    kImageSlow2 = 1005,
    kIdentified = 1010,
    kNotIdentified = 1011,
    kImageBad = 1013,
    kImagePartial = 1015,
    kImagePartial2 = 1016,
    kImageFast = 1017,
    kImageTaken = 1022,
    kImageGood = 1023,
    kEnrollProgress = 1037,
    kEnrollTimeout = 1038,
    kIdentifiedToken = 1060,
};

constexpr int kSidMismatch = 0x21, kNoSpace = 0xb;

using EventProc = void (*)(int event, int a, int b, uint8_t* data, int size);

struct Library {
    int (*initialize)(const uint8_t* key, int size);
    int (*cancel)();
    int (*setGroup)(int user, const char* path);
    int (*setDataPath)(int type, const char* path, int size);
    int (*checkSid)(int user, uint64_t sid);
    int (*preEnroll)(int user, int print);
    int (*enroll)();
    int (*checkToken)(const uint8_t* token, int size);
    int (*getAuthenticatorId)(uint64_t* id);
    int (*authenticate)(int user, const uint32_t* prints, uint32_t count, uint64_t operation);
    int (*remove)(int user, int print);
    int (*list)(int user, int* prints, int* count);
    void (*setCallback)(EventProc);
    int (*extra)(int request, const void* in, int size, uint8_t* out, int* outSize);

    bool load() {
        void* lib = dlopen("libRbsFlow.so", RTLD_NOW);
        if (!lib) {
            ALOGE("%s", dlerror());
            return false;
        }
        bool ok = true;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            if (!fn) ALOGE("no %s", name);
            ok = ok && fn;
        };
        get(initialize, "rbs_initialize");
        get(cancel, "rbs_cancel");
        get(setGroup, "rbs_active_user_group");
        get(setDataPath, "rbs_set_data_path");
        get(checkSid, "rbs_chk_secure_id");
        get(preEnroll, "rbs_pre_enroll");
        get(enroll, "rbs_enroll");
        get(checkToken, "rbs_chk_auth_token");
        get(getAuthenticatorId, "rbs_get_authenticator_id");
        get(authenticate, "rbs_authenticator");
        get(remove, "rbs_remove_fingerprint");
        get(list, "rbs_get_fingerprint_ids");
        get(setCallback, "rbs_set_on_callback_proc");
        get(extra, "rbs_extra_api");
        return ok;
    }

    int extraIn(int request, const void* in, int size) {
        uint8_t out[32] = {};
        int outSize = sizeof(out);
        return extra(request, in, size, out, &outSize);
    }
};

Library lib;

// The key that signs "a finger matched", wrapped by the key service of the
// secure world for the fingerprint app. The kernel passes no other request of
// this kind. Never log it.
bool getAuthKey(std::vector<uint8_t>& key) {
    void* tee = dlopen("libets_teeclient_v3.so", RTLD_NOW);
    if (!tee) {
        ALOGE("%s", dlerror());
        return false;
    }
    auto start = reinterpret_cast<int (*)(void**, const char*, int)>(dlsym(tee, "qsc_start_app"));
    auto stop = reinterpret_cast<int (*)(void**)>(dlsym(tee, "qsc_shutdown_app"));
    auto send = reinterpret_cast<int (*)(void*, const void*, int, void*, int*)>(
            dlsym(tee, "ets_keymaster_issue_send_modified_cmd_req"));
    void* app = nullptr;
    if (!start || !stop || !send || start(&app, "keymaster64", 0x2400) || !app) {
        ALOGE("the key service does not answer");
        return false;
    }
    const uint32_t request[2] = {0x205, 2 /* fingerprint */};
    struct {
        uint32_t status, unused, size;
        uint8_t key[0x400];
    } answer = {};
    static_assert(sizeof(answer) == 0x40c);
    int size = sizeof(answer);
    const int ret = send(app, request, sizeof(request), &answer, &size);
    const bool ok = !ret && !answer.status && answer.size && answer.size <= 0x100;
    if (ok) {
        key.assign(answer.key, answer.key + answer.size);
    } else {
        ALOGE("no key for the fingerprint app: %d, %u", ret, answer.status);
    }
    memset_explicit(&answer, 0, sizeof(answer));
    stop(&app);
    return ok;
}

// The modem's start script finds persist first. Not worth more than a few
// seconds: the sensor also works without, only less well.
void waitForCalibration() {
    char value[PROP_VALUE_MAX];
    for (int i = 0; i < 100; i++) {
        if (__system_property_get(kCalibrationReady, value) > 0) return;
        std::this_thread::sleep_for(100ms);
    }
    ALOGW("no calibration of the sensor");
}

hw_auth_token_t pack(const keymaster::HardwareAuthToken& in) {
    hw_auth_token_t t = {};
    t.version = HW_AUTH_TOKEN_VERSION;
    t.challenge = in.challenge;
    t.user_id = in.userId;
    t.authenticator_id = in.authenticatorId;
    t.authenticator_type = htobe32(static_cast<uint32_t>(in.authenticatorType));
    t.timestamp = htobe64(in.timestamp.milliSeconds);
    if (in.mac.size() == sizeof(t.hmac)) memcpy(t.hmac, in.mac.data(), sizeof(t.hmac));
    return t;
}

keymaster::HardwareAuthToken unpack(const hw_auth_token_t& t) {
    keymaster::HardwareAuthToken out;
    out.challenge = t.challenge;
    out.userId = t.user_id;
    out.authenticatorId = t.authenticator_id;
    out.authenticatorType =
            static_cast<keymaster::HardwareAuthenticatorType>(be32toh(t.authenticator_type));
    out.timestamp.milliSeconds = be64toh(t.timestamp);
    out.mac.assign(std::begin(t.hmac), std::end(t.hmac));
    return out;
}

// The library and its app do one thing at a time: all calls go through here.
class Worker {
  public:
    Worker() : thread_([this] { run(); }) {}

    void post(std::function<void()> job) {
        std::lock_guard l(lock_);
        jobs_.push_back(std::move(job));
        wake_.notify_one();
    }

  private:
    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock l(lock_);
                wake_.wait(l, [this] { return !jobs_.empty(); });
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }

    std::mutex lock_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> jobs_;
    std::thread thread_;
};

class Session;

class Reader {
  public:
    enum class Task { kNone, kEnroll, kAuthenticate, kDetect };

    bool start();
    // Whether start() went well. Until then only the queue may hold calls.
    std::atomic<bool> working = false;
    void onEvent(int event, int a, int b, const uint8_t* data, int size);
    void touch(bool down);

    Worker worker;
    std::mutex lock;
    // The rest is under lock.
    std::shared_ptr<Session> session;
    Task task = Task::kNone;
    uint64_t taskId = 0;
    int fails(int user);
    void setFails(int user, int count);
    std::map<int, std::chrono::steady_clock::time_point> paused;  // until, by user

  private:
    // The panel's bright spot under the finger, the sensor's only light. The
    // panel driver ends it after two seconds in any case.
    void light(bool on);

    std::map<int, int> fails_;  // by user, a copy of what is on disk
    bool down_ = false;  // worker only
    std::atomic<bool> lit_ = false;
};

Reader reader;

class Session : public BnSession {
  public:
    Session(int user, std::shared_ptr<ISessionCallback> cb) : user_(user), cb_(std::move(cb)) {}

    // What to do on the callback, or nothing after the session's end
    const std::shared_ptr<ISessionCallback>& cb() const { return cb_; }
    int user() const { return user_; }

    ScopedAStatus generateChallenge() override {
        reader.worker.post([self = ref<Session>()] {
            do {
                arc4random_buf(&self->challenge_, sizeof(self->challenge_));
            } while (!self->challenge_);
            self->cb_->onChallengeGenerated(self->challenge_);
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus revokeChallenge(int64_t challenge) override {
        reader.worker.post([self = ref<Session>(), challenge] {
            if (self->challenge_ == challenge) self->challenge_ = 0;
            self->cb_->onChallengeRevoked(challenge);
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus enroll(const keymaster::HardwareAuthToken& hat,
                         std::shared_ptr<common::ICancellationSignal>* out) override {
        const uint64_t id = begin(Reader::Task::kEnroll, out);
        reader.worker.post([self = ref<Session>(), id, hat] {
            if (self->running(id)) self->doEnroll(id, hat);
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus authenticate(int64_t operation,
                               std::shared_ptr<common::ICancellationSignal>* out) override {
        const uint64_t id = begin(Reader::Task::kAuthenticate, out);
        reader.worker.post([self = ref<Session>(), id, operation] {
            if (!self->running(id) || self->lockedOut(id)) return;
            if (!reader.working) return self->fail(id, Error::HW_UNAVAILABLE);
            const int ret = lib.authenticate(self->user_, nullptr, 0, operation);
            if (ret) {
                ALOGE("authenticate: %d", ret);
                self->fail(id, Error::UNABLE_TO_PROCESS);
            }
        });
        return ScopedAStatus::ok();
    }

    // Not offered in the sensor's properties: any touch counts.
    ScopedAStatus detectInteraction(std::shared_ptr<common::ICancellationSignal>* out) override {
        begin(Reader::Task::kDetect, out);
        return ScopedAStatus::ok();
    }

    ScopedAStatus enumerateEnrollments() override {
        reader.worker.post([self = ref<Session>()] {
            self->cb_->onEnrollmentsEnumerated(self->prints());
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus removeEnrollments(const std::vector<int32_t>& ids) override {
        reader.worker.post([self = ref<Session>(), ids] {
            std::vector<int32_t> gone;
            for (int id : ids) {
                // 0 would mean all of them.
                const int ret = id && reader.working ? lib.remove(self->user_, id) : -1;
                if (!ret) {
                    gone.push_back(id);
                } else {
                    ALOGE("remove: %d", ret);
                }
            }
            if (gone.size() == ids.size()) {
                self->cb_->onEnrollmentsRemoved(gone);
            } else {
                self->cb_->onError(Error::UNABLE_TO_REMOVE, 0);
            }
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus getAuthenticatorId() override {
        reader.worker.post([self = ref<Session>()] {
            self->cb_->onAuthenticatorIdRetrieved(self->authenticatorId());
        });
        return ScopedAStatus::ok();
    }

    // The ID belongs to the enrolled prints and only changes with them. Android
    // asks for this only on devices with several strong sensors.
    ScopedAStatus invalidateAuthenticatorId() override {
        reader.worker.post([self = ref<Session>()] {
            ALOGW("the authenticator ID stays the same");
            self->cb_->onAuthenticatorIdInvalidated(self->authenticatorId());
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus resetLockout(const keymaster::HardwareAuthToken& hat) override {
        reader.worker.post([self = ref<Session>(), hat] {
            if (!reader.working) {
                self->cb_->onError(Error::HW_UNAVAILABLE, 0);
                return;
            }
            const hw_auth_token_t token = pack(hat);
            const int ret = lib.checkToken(reinterpret_cast<const uint8_t*>(&token), sizeof(token));
            if (ret) {
                ALOGE("the proof of the PIN was refused: %d", ret);
                self->cb_->onError(Error::UNABLE_TO_PROCESS, 0);
                return;
            }
            {
                std::lock_guard l(reader.lock);
                reader.setFails(self->user_, 0);
                reader.paused.erase(self->user_);
            }
            self->cb_->onLockoutCleared();
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus close() override {
        stopTask(0, false);
        reader.worker.post([self = ref<Session>()] {
            reader.touch(false);
            {
                std::lock_guard l(reader.lock);
                if (reader.session == self) reader.session.reset();
            }
            self->cb_->onSessionClosed();
        });
        return ScopedAStatus::ok();
    }

    ScopedAStatus onPointerDown(int32_t, int32_t, int32_t, float, float) override {
        uint64_t detect = 0;
        {
            std::lock_guard l(reader.lock);
            if (reader.task == Reader::Task::kDetect) detect = reader.taskId;
        }
        if (detect && finish(detect)) cb_->onInteractionDetected();
        return ScopedAStatus::ok();
    }

    // Android lights the finger, then says so here.
    ScopedAStatus onUiReady() override {
        reader.worker.post([] { reader.touch(true); });
        return ScopedAStatus::ok();
    }

    ScopedAStatus onPointerUp(int32_t) override {
        reader.worker.post([] { reader.touch(false); });
        return ScopedAStatus::ok();
    }

    ScopedAStatus enrollWithContext(const keymaster::HardwareAuthToken& hat,
                                    const common::OperationContext&,
                                    std::shared_ptr<common::ICancellationSignal>* out) override {
        return enroll(hat, out);
    }
    ScopedAStatus authenticateWithContext(
            int64_t operation, const common::OperationContext&,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        return authenticate(operation, out);
    }
    ScopedAStatus detectInteractionWithContext(
            const common::OperationContext&,
            std::shared_ptr<common::ICancellationSignal>* out) override {
        return detectInteraction(out);
    }
    ScopedAStatus onPointerDownWithContext(const PointerContext& c) override {
        return onPointerDown(c.pointerId, c.x, c.y, c.minor, c.major);
    }
    ScopedAStatus onPointerUpWithContext(const PointerContext& c) override {
        return onPointerUp(c.pointerId);
    }
    ScopedAStatus onPointerCancelWithContext(const PointerContext& c) override {
        return onPointerUp(c.pointerId);
    }
    ScopedAStatus onContextChanged(const common::OperationContext&) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus setIgnoreDisplayTouches(bool) override { return ScopedAStatus::ok(); }

    // Ends the running task. False when it is not the running one any more, so
    // that Android hears of the end once.
    bool finish(uint64_t id) {
        std::lock_guard l(reader.lock);
        if (reader.task == Reader::Task::kNone || (id && reader.taskId != id)) return false;
        reader.task = Reader::Task::kNone;
        return true;
    }

    void fail(uint64_t id, Error error) {
        if (finish(id)) cb_->onError(error, 0);
    }

    // Goes around the queue, because a running task may keep the library busy.
    void stopTask(uint64_t id, bool tell) {
        Reader::Task task;
        {
            std::lock_guard l(reader.lock);
            task = reader.task;
        }
        if (!finish(id)) return;
        if (task != Reader::Task::kDetect && reader.working) {
            const int ret = lib.cancel();
            if (ret) ALOGE("cancel: %d", ret);
        }
        if (tell) cb_->onError(Error::CANCELED, 0);
    }

  private:
    class Cancel : public common::BnCancellationSignal {
      public:
        Cancel(std::shared_ptr<Session> session, uint64_t id)
            : session_(std::move(session)), id_(id) {}
        ScopedAStatus cancel() override {
            session_->stopTask(id_, true);
            return ScopedAStatus::ok();
        }

      private:
        std::shared_ptr<Session> session_;
        uint64_t id_;
    };

    uint64_t begin(Reader::Task task, std::shared_ptr<common::ICancellationSignal>* out) {
        uint64_t id;
        {
            std::lock_guard l(reader.lock);
            reader.task = task;
            id = ++reader.taskId;
        }
        *out = ndk::SharedRefBase::make<Cancel>(ref<Session>(), id);
        return id;
    }

    bool running(uint64_t id) {
        std::lock_guard l(reader.lock);
        return reader.task != Reader::Task::kNone && reader.taskId == id;
    }

    bool lockedOut(uint64_t id) {
        int64_t wait = 0;
        bool permanent;
        {
            std::lock_guard l(reader.lock);
            permanent = reader.fails(user_) >= kFailsUntilPin;
            auto it = reader.paused.find(user_);
            if (it != reader.paused.end()) {
                wait = std::chrono::ceil<std::chrono::milliseconds>(
                               it->second - std::chrono::steady_clock::now()).count();
            }
        }
        if (!permanent && wait <= 0) return false;
        if (!finish(id)) return true;
        if (permanent) {
            cb_->onLockoutPermanent();
        } else {
            cb_->onLockoutTimed(wait);
        }
        return true;
    }

    std::vector<int32_t> prints() {
        if (!reader.working) return {};
        int ids[kMaxPrints] = {}, count = 0;
        const int ret = lib.list(user_, ids, &count);
        if (ret || count < 0 || count > kMaxPrints) {
            ALOGE("list: %d, %d prints", ret, count);
            return {};
        }
        return {ids, ids + count};
    }

    int64_t authenticatorId() {
        if (!reader.working) return 0;
        uint64_t id = 0;
        const int ret = lib.getAuthenticatorId(&id);
        if (ret) ALOGE("authenticator ID: %d", ret);
        return ret ? 0 : id;
    }

    void doEnroll(uint64_t id, const keymaster::HardwareAuthToken& hat) {
        if (!reader.working) return fail(id, Error::HW_UNAVAILABLE);
        const hw_auth_token_t token = pack(hat);
        if (!challenge_ || hat.challenge != challenge_ || hat.mac.size() != sizeof(token.hmac)) {
            ALOGE("enroll: not the proof of the PIN that was asked for");
            return fail(id, Error::UNABLE_TO_PROCESS);
        }
        int ret = lib.checkToken(reinterpret_cast<const uint8_t*>(&token), sizeof(token));
        if (ret) {
            ALOGE("enroll: the proof of the PIN was refused: %d", ret);
            return fail(id, Error::UNABLE_TO_PROCESS);
        }
        ret = lib.checkSid(user_, token.user_id);
        if (ret == kSidMismatch) {
            // Prints from before the PIN was removed and set again
            ALOGW("enroll: removing prints of an older PIN");
            lib.remove(user_, 0);
            ret = lib.checkSid(user_, token.user_id);
        }
        if (ret) {
            ALOGE("enroll: the user was refused: %d", ret);
            return fail(id, Error::UNABLE_TO_PROCESS);
        }
        for (int tries = 0; tries < 8; tries++) {
            // An ID that is in use is refused; take another one.
            ret = lib.preEnroll(user_, 1 + arc4random_uniform(INT32_MAX - 1));
            if (!ret || ret == kNoSpace) break;
        }
        if (ret) {
            ALOGE("enroll: no place for a print: %d", ret);
            return fail(id, ret == kNoSpace ? Error::NO_SPACE : Error::UNABLE_TO_PROCESS);
        }
        const int32_t timeout = kEnrollTimeoutSec;
        ret = lib.extraIn(kExtraEnrollTimeout, &timeout, sizeof(timeout));
        if (ret) ALOGW("enroll: timeout not set: %d", ret);
        ret = lib.enroll();
        if (ret) {
            ALOGE("enroll: %d", ret);
            fail(id, Error::UNABLE_TO_PROCESS);
        }
    }

    const int user_;
    const std::shared_ptr<ISessionCallback> cb_;
    int64_t challenge_ = 0;  // worker only
};

bool Reader::start() {
    if (!lib.load()) return false;
    lib.setCallback([](int event, int a, int b, uint8_t* data, int size) {
        reader.onEvent(event, a, b, data, size);
    });
    waitForCalibration();
    if (!serveSecureFiles(kFiles, kCalibration)) return false;
    lib.setDataPath(1, kFiles, strlen(kFiles));
    std::vector<uint8_t> key;
    if (!getAuthKey(key)) return false;
    const int ret = lib.initialize(key.data(), key.size());
    memset_explicit(key.data(), 0, key.size());
    if (ret) ALOGE("the sensor or its app does not start: %d", ret);
    return !ret;
}

// Worker only
void Reader::touch(bool down) {
    if (!working || (!down && !down_)) return;
    // Android does not report the lift that follows a finished enrolment.
    if (down && down_) touch(false);
    down_ = down;
    const int32_t request[2] = {down ? kTouchDown : kTouchUp, kUnlockType};
    if (down) {
        std::lock_guard l(lock);
        if (task == Task::kNone) {
            down_ = false;
            return;
        }
    }
    if (down) light(true);
    const int ret = lib.extraIn(kExtraTouch, request, down ? sizeof(request) : sizeof(request[0]));
    if (ret) ALOGE("touch: %d", ret);
    if (!down) light(false);
}

void Reader::light(bool on) {
    if (on) {
        char allowed[PROP_VALUE_MAX] = {};
        __system_property_get("persist.vendor.fingerprint.panel_light", allowed);
        if (allowed[0] == '0') return;
        lit_ = true;
    } else if (!lit_.exchange(false)) {
        return;
    }
    const int fd = open(kLightNode, O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, on ? "1" : "0", 1) != 1) ALOGE("light: %s", strerror(errno));
    if (fd >= 0) ::close(fd);
    // It starts with the panel's next frames.
    if (on) std::this_thread::sleep_for(40ms);
}

// On a thread of the library. It must not be called from here.
void Reader::onEvent(int event, int a, int b, const uint8_t* data, int size) {
    std::shared_ptr<Session> s;
    Task now;
    uint64_t id;
    {
        std::lock_guard l(lock);
        s = session;
        now = task;
        id = taskId;
    }
    ALOGI("event %d", event);
    switch (event) {
    case kImageTaken:
    case kIdentified:
    case kIdentifiedToken:
    case kNotIdentified:
    case kImageBad:
    case kImagePartial:
    case kImagePartial2:
    case kImageFast:
        // The sensor is done, whether the finger is still there or not. After a
        // match, Android does not report the lift.
        light(false);
        break;
    default:
        break;
    }
    if (!s || now == Task::kNone) return;
    auto acquired = [&](AcquiredInfo info) { s->cb()->onAcquired(info, 0); };

    switch (event) {
    case kEnrollFailed:
    case kEnrollCanceled:
        if (now == Task::kEnroll) s->fail(id, Error::UNABLE_TO_PROCESS);
        break;
    case kEnrollTimeout:
        s->fail(id, Error::TIMEOUT);
        break;
    case kEnrollProgress:
        if (now != Task::kEnroll) break;
        if (b < 0) break;
        if (b == 0 && !s->finish(id)) break;
        s->cb()->onEnrollmentProgress(a, b);
        break;
    case kIdentified:
    case kNotIdentified:
    case kIdentifiedToken:
        if (now != Task::kAuthenticate) break;
        if (b && size == sizeof(hw_auth_token_t)) {
            hw_auth_token_t token;
            memcpy(&token, data, sizeof(token));
            {
                std::lock_guard l(lock);
                setFails(s->user(), 0);
            }
            if (s->finish(id)) s->cb()->onAuthenticationSucceeded(b, unpack(token));
        } else if (!b) {
            int count;
            {
                std::lock_guard l(lock);
                setFails(s->user(), fails(s->user()) + 1);
                count = fails(s->user());
                if (count % kFailsPerPause == 0) {
                    paused[s->user()] = std::chrono::steady_clock::now() + kPause;
                }
            }
            s->cb()->onAuthenticationFailed();
            if (count % kFailsPerPause) break;
            // Too many: end the task and say so.
            if (!s->finish(id)) break;
            worker.post([] { lib.cancel(); });
            if (count >= kFailsUntilPin) {
                s->cb()->onLockoutPermanent();
            } else {
                s->cb()->onLockoutTimed(std::chrono::milliseconds(kPause).count());
            }
        } else {
            ALOGE("a match without its proof (%d bytes) does not count", size);
        }
        break;
    case kImageGood:
        acquired(AcquiredInfo::GOOD);
        break;
    case kImagePartial:
    case kImagePartial2:
        acquired(AcquiredInfo::PARTIAL);
        break;
    case kImageBad:
        acquired(AcquiredInfo::INSUFFICIENT);
        break;
    case kImageSlow:
    case kImageSlow2:
        acquired(AcquiredInfo::TOO_SLOW);
        break;
    case kImageFast:
        acquired(AcquiredInfo::TOO_FAST);
        break;
    default:
        break;
    }
}

std::string failsFile(int user) { return userFolder(user) + "/wrong-tries"; }

// Wrong tries since the last match or PIN. They are on disk, so that a restart of
// this service gives nobody new ones. A count that cannot be read asks for the PIN.
int Reader::fails(int user) {
    if (auto it = fails_.find(user); it != fails_.end()) return it->second;
    int count = kFailsUntilPin;
    const std::string path = failsFile(user);
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char text[16] = {};
        const ssize_t n = read(fd, text, sizeof(text) - 1);
        ::close(fd);
        char* end = text;
        const long value = n > 0 ? strtol(text, &end, 10) : -1;
        if (end != text && *end == '\n' && value >= 0 && value < kFailsUntilPin) count = value;
    } else if (errno == ENOENT) {
        count = 0;
    } else {
        ALOGE("%s: %s", path.c_str(), strerror(errno));
    }
    // How much of the pause was left is unknown: start it again.
    if (count && count % kFailsPerPause == 0) {
        paused[user] = std::chrono::steady_clock::now() + kPause;
    }
    return fails_[user] = count;
}

void Reader::setFails(int user, int count) {
    if (fails(user) == count) return;
    fails_[user] = count;
    const std::string path = failsFile(user), next = path + ".new";
    const std::string text = std::to_string(count) + "\n";
    const int fd = open(next.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) &&
              !fsync(fd);
    if (fd >= 0) ::close(fd);
    ok = ok && !rename(next.c_str(), path.c_str());
    // The new name must survive a power cut too.
    if (ok) {
        const int folder = open(userFolder(user).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        ok = folder >= 0 && !fsync(folder);
        if (folder >= 0) ::close(folder);
    }
    if (ok) return;
    ALOGE("%s: %s", path.c_str(), strerror(errno));
    // A restart would forget this wrong try: ask for the PIN.
    if (count) fails_[user] = kFailsUntilPin;
}

class Fingerprint : public BnFingerprint {
  public:
    ScopedAStatus getSensorProps(std::vector<SensorProps>* out) override {
        SensorProps p;
        p.commonProps.sensorId = kSensorId;
        p.commonProps.sensorStrength = common::SensorStrength::STRONG;
        p.commonProps.maxEnrollmentsPerUser = kMaxPrints;
        p.commonProps.componentInfo = {{"sensor", "Egis ET528", "", "", ""}};
        p.sensorType = FingerprintSensorType::UNDER_DISPLAY_OPTICAL;
        SensorLocation place;
        place.sensorLocationX = kSensorX;
        place.sensorLocationY = kSensorY;
        place.sensorRadius = kSensorRadius;
        p.sensorLocations = {place};
        p.supportsNavigationGestures = false;
        p.supportsDetectInteraction = false;
        p.halHandlesDisplayTouches = false;
        p.halControlsIllumination = false;
        *out = {p};
        return ScopedAStatus::ok();
    }

    ScopedAStatus createSession(int32_t, int32_t user, const std::shared_ptr<ISessionCallback>& cb,
                                std::shared_ptr<ISession>* out) override {
        auto session = ndk::SharedRefBase::make<Session>(user, cb);
        bool busy;
        {
            std::lock_guard l(reader.lock);
            // Left over when Android restarted without closing its session
            busy = reader.task == Reader::Task::kEnroll ||
                   reader.task == Reader::Task::kAuthenticate;
            reader.session = session;
            reader.task = Reader::Task::kNone;
        }
        reader.worker.post([user, busy] {
            if (!reader.working) return;
            if (busy) lib.cancel();
            const std::string path = userFolder(user);
            const int ret = lib.setGroup(user, path.c_str());
            if (ret) ALOGE("user %d: %d", user, ret);
        });
        *out = session;
        return ScopedAStatus::ok();
    }
};

}  // namespace

// libRbsFlow reads the battery's temperature through the HIDL health service,
// which does not exist here. Android's linker takes this function instead.
// Tenths of a degree; 0 means success.
extern "C" __attribute__((visibility("default"))) int getTemperatureFromHealthInfo(int* out) {
    char text[16] = {};
    const int fd = open(kBatteryTemp, O_RDONLY | O_CLOEXEC);
    const ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
    if (fd >= 0) ::close(fd);
    *out = n > 0 ? atoi(text) : 250;
    return 0;
}

int main() {
    // Android waits for this service at boot, so it is there even when the reader
    // is not. Then every request ends with "not available".
    reader.worker.post([] {
        reader.working = reader.start();
        if (!reader.working) ALOGE("no fingerprint reader");
    });
    auto service = ndk::SharedRefBase::make<Fingerprint>();
    const std::string name = std::string(IFingerprint::descriptor) + "/default";
    LOG_ALWAYS_FATAL_IF(AServiceManager_addService(service->asBinder().get(), name.c_str()) !=
                                STATUS_OK, "cannot register %s", name.c_str());
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 1;
}
