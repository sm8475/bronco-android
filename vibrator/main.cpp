// Vibrator service for the force feedback device of qcom-pm8350b-haptics.
// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "vibrator-bronco"

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

using namespace aidl::android::hardware::vibrator;
using ndk::ScopedAStatus;
using Callback = std::shared_ptr<IVibratorCallback>;

namespace {

constexpr int kMaxLengthMs = 0xffff;  // of one kernel effect
constexpr int kMaxDelayMs = 1000, kMaxPrimitives = 16, kLowTickMs = 12;

ScopedAStatus unsupported() {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus illegal() {
    return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
}

ScopedAStatus failed() {
    return ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
}

int openMotor() {
    std::unique_ptr<DIR, int (*)(DIR*)> dir(opendir("/dev/input"), closedir);
    while (dirent* entry = dir ? readdir(dir.get()) : nullptr) {
        if (strncmp(entry->d_name, "event", 5)) continue;
        android::base::unique_fd fd(
                open((std::string("/dev/input/") + entry->d_name).c_str(), O_RDWR | O_CLOEXEC));
        char name[64] = {};
        if (fd >= 0 && ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) > 0 &&
            !strcmp(name, "qcom-hv-haptics"))
            return fd.release();
    }
    return -1;
}

class Vibrator : public BnVibrator {
  public:
    explicit Vibrator(int fd) : mFd(fd) {
        std::thread([this] { notifyLoop(); }).detach();
    }

    ScopedAStatus getCapabilities(int32_t* out) override {
        *out = mFd < 0 ? 0 : CAP_ON_CALLBACK | CAP_PERFORM_CALLBACK | CAP_AMPLITUDE_CONTROL |
                             CAP_COMPOSE_EFFECTS;
        return ScopedAStatus::ok();
    }

    ScopedAStatus off() override {
        std::lock_guard lock(mLock);
        play(false);
        finish();
        return ScopedAStatus::ok();
    }

    ScopedAStatus on(int32_t timeoutMs, const Callback& callback) override {
        if (timeoutMs <= 0) return illegal();
        std::lock_guard lock(mLock);
        ff_effect effect = {.type = FF_CONSTANT, .id = mId};
        effect.u.constant.level = 0x7fff;
        // Longer ones are cut there; a vibration must always end by itself.
        effect.replay.length = std::min(timeoutMs, kMaxLengthMs);
        return start(effect, mAmplitude, timeoutMs, callback);
    }

    ScopedAStatus perform(Effect type, EffectStrength strength, const Callback& callback,
                          int32_t* out) override {
        int16_t data[3] = {static_cast<int16_t>(type), 0, 0};
        ff_effect effect = {.type = FF_PERIODIC};
        effect.u.periodic.waveform = FF_CUSTOM;
        effect.u.periodic.custom_data = data;
        effect.u.periodic.custom_len = sizeof(data);
        switch (strength) {
            case EffectStrength::LIGHT: effect.u.periodic.magnitude = 0x3fff; break;
            case EffectStrength::MEDIUM: effect.u.periodic.magnitude = 0x5fff; break;
            case EffectStrength::STRONG: effect.u.periodic.magnitude = 0x7fff; break;
            default: return unsupported();
        }
        if (std::find(kEffects.begin(), kEffects.end(), type) == kEffects.end())
            return unsupported();
        std::lock_guard lock(mLock);
        effect.id = mId;
        // The kernel fills in how long the waveform lasts.
        return start(effect, 1, 0, callback, data, out);
    }

    ScopedAStatus getSupportedEffects(std::vector<Effect>* out) override {
        *out = mFd < 0 ? std::vector<Effect>{} : kEffects;
        return ScopedAStatus::ok();
    }

    ScopedAStatus setAmplitude(float amplitude) override {
        if (!(amplitude > 0 && amplitude <= 1)) return illegal();
        std::lock_guard lock(mLock);
        mAmplitude = amplitude;
        return gain(amplitude) ? ScopedAStatus::ok() : failed();
    }

    ScopedAStatus setExternalControl(bool) override { return unsupported(); }

    // Android drags sliders over a texture of very soft ticks. This motor has no
    // waveform that soft, and without the primitive Android buzzes instead. So
    // the tick exists, but is silent.
    ScopedAStatus getCompositionDelayMax(int32_t* out) override {
        *out = kMaxDelayMs;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCompositionSizeMax(int32_t* out) override {
        *out = kMaxPrimitives;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* out) override {
        *out = {CompositePrimitive::NOOP, CompositePrimitive::LOW_TICK};
        return ScopedAStatus::ok();
    }
    ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive, int32_t* out) override {
        if (primitive == CompositePrimitive::NOOP) *out = 0;
        else if (primitive == CompositePrimitive::LOW_TICK) *out = kLowTickMs;
        else return unsupported();
        return ScopedAStatus::ok();
    }
    ScopedAStatus compose(const std::vector<CompositeEffect>& effects,
                          const Callback& callback) override {
        if (effects.empty() || effects.size() > kMaxPrimitives) return illegal();
        int32_t lengthMs = 0;
        for (const CompositeEffect& e : effects) {
            int32_t primitiveMs;
            if (e.delayMs < 0 || e.delayMs > kMaxDelayMs || !(e.scale >= 0 && e.scale <= 1))
                return illegal();
            if (!getPrimitiveDuration(e.primitive, &primitiveMs).isOk()) return unsupported();
            lengthMs += e.delayMs + primitiveMs;
        }
        std::lock_guard lock(mLock);
        if (mPending) play(false);
        finish();
        expect(lengthMs, callback);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>*) override {
        return unsupported();
    }
    ScopedAStatus alwaysOnEnable(int32_t, Effect, EffectStrength) override {
        return unsupported();
    }
    ScopedAStatus alwaysOnDisable(int32_t) override { return unsupported(); }
    ScopedAStatus getResonantFrequency(float*) override { return unsupported(); }
    ScopedAStatus getQFactor(float*) override { return unsupported(); }
    ScopedAStatus getFrequencyResolution(float*) override { return unsupported(); }
    ScopedAStatus getFrequencyMinimum(float*) override { return unsupported(); }
    ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>*) override { return unsupported(); }
    ScopedAStatus getPwlePrimitiveDurationMax(int32_t*) override { return unsupported(); }
    ScopedAStatus getPwleCompositionSizeMax(int32_t*) override { return unsupported(); }
    ScopedAStatus getSupportedBraking(std::vector<Braking>*) override { return unsupported(); }
    ScopedAStatus composePwle(const std::vector<PrimitivePwle>&, const Callback&) override {
        return unsupported();
    }
    ScopedAStatus performVendorEffect(const VendorEffect&, const Callback&) override {
        return unsupported();
    }
    ScopedAStatus getFrequencyToOutputAccelerationMap(
            std::vector<FrequencyAccelerationMapEntry>*) override {
        return unsupported();
    }
    ScopedAStatus getPwleV2PrimitiveDurationMaxMillis(int32_t*) override { return unsupported(); }
    ScopedAStatus getPwleV2CompositionSizeMax(int32_t*) override { return unsupported(); }
    ScopedAStatus getPwleV2PrimitiveDurationMinMillis(int32_t*) override { return unsupported(); }
    ScopedAStatus composePwleV2(const CompositePwleV2&, const Callback&) override {
        return unsupported();
    }

  private:
    using Clock = std::chrono::steady_clock;

    // The waveforms in the device tree
    const std::vector<Effect> kEffects = {
            Effect::CLICK, Effect::DOUBLE_CLICK, Effect::TICK,        Effect::THUD,
            Effect::POP,   Effect::HEAVY_CLICK,  Effect::TEXTURE_TICK};

    bool send(uint16_t code, int32_t value) {
        input_event event = {.type = EV_FF, .code = code, .value = value};
        return write(mFd, &event, sizeof(event)) == sizeof(event);
    }

    bool gain(float amplitude) {
        // The motor's force follows the drive voltage, so linear is right.
        return send(FF_GAIN, static_cast<int32_t>(amplitude * 0xffff));
    }

    bool play(bool on) { return mId < 0 || send(mId, on); }

    // Tell the previous caller that its vibration is over.
    void finish() {
        mPending = false;
        if (Callback callback = std::move(mCallback)) {
            mCallback = nullptr;
            callback->onComplete();
        }
        mWake.notify_all();
    }

    ScopedAStatus start(ff_effect& effect, float amplitude, int32_t lengthMs,
                        const Callback& callback, const int16_t* data = nullptr,
                        int32_t* out = nullptr) {
        play(false);
        finish();
        // The kernel refuses to change an effect's type in place.
        if (mId >= 0 && mType != effect.type) {
            ioctl(mFd, EVIOCRMFF, mId);
            mId = effect.id = -1;
        }
        if (ioctl(mFd, EVIOCSFF, &effect) < 0) {
            PLOG(ERROR) << "upload";
            return failed();
        }
        mId = effect.id;
        mType = effect.type;
        if (data) lengthMs = data[1] * 1000 + data[2];
        if (!gain(amplitude) || !play(true)) {
            PLOG(ERROR) << "play";
            return failed();
        }
        if (out) *out = lengthMs;
        expect(lengthMs, callback);
        return ScopedAStatus::ok();
    }

    void expect(int32_t lengthMs, const Callback& callback) {
        mCallback = callback;
        mEnd = Clock::now() + std::chrono::milliseconds(lengthMs);
        mPending = true;
        mWake.notify_all();
    }

    void notifyLoop() {
        std::unique_lock lock(mLock);
        for (;;) {
            if (!mPending) {
                mWake.wait(lock);
            } else if (Clock::now() < mEnd) {
                mWake.wait_until(lock, mEnd);
            } else {
                play(false);
                finish();
            }
        }
    }

    const int mFd;
    std::mutex mLock;
    std::condition_variable mWake;
    Callback mCallback;
    Clock::time_point mEnd;
    bool mPending = false;
    float mAmplitude = 1;
    int16_t mId = -1;
    uint16_t mType = 0;
};

}  // namespace

int main() {
    int fd = openMotor();
    // Android waits for a declared service at boot, so register in any case.
    if (fd < 0) LOG(ERROR) << "no vibration motor";
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto vibrator = ndk::SharedRefBase::make<Vibrator>(fd);
    std::string name = std::string(Vibrator::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(vibrator->asBinder().get(), name.c_str()), STATUS_OK);
    ABinderProcess_joinThreadPool();
    return 1;
}
