// Measure the coil resistance of both speakers once on every phone and store it for
// the audio service. The DSP adds a quiet test tone of its own, we play only silence.
// Without a stored result the driver keeps the speakers quiet.
#define LOG_TAG "speaker-calibration"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <tinyalsa/asoundlib.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "BroncoControls.h"

namespace {

constexpr char kFile[] = "/data/vendor/audio/speaker-calibration";
constexpr int kSuccess = 4, kFailed = 5, kTimedOut = 7;
constexpr int kSeconds = 30;
// The coils must be at rest: above this the phone is too warm to measure them.
constexpr long kMaxDegrees = 45;

using Mixer = std::unique_ptr<struct mixer, decltype(&mixer_close)>;
using Pcm = std::unique_ptr<struct pcm, decltype(&pcm_close)>;

bool set(struct mixer* mixer, const char* name, const std::string& value) {
    struct mixer_ctl* ctl = mixer_get_ctl_by_name(mixer, name);
    int number;
    if (ctl != nullptr) {
        if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM) {
            if (mixer_ctl_set_enum_by_string(ctl, value.c_str()) == 0) return true;
        } else if (android::base::ParseInt(value, &number) &&
                   mixer_ctl_set_value(ctl, 0, number) == 0) {
            return true;
        }
    }
    LOG(ERROR) << name << " does not take " << value;
    return false;
}

std::vector<long> get(struct mixer* mixer, const char* name, size_t count) {
    std::vector<long> all(8);
    struct mixer_ctl* ctl = mixer_get_ctl_by_name(mixer, name);
    const size_t values = ctl == nullptr ? 0 : mixer_ctl_get_num_values(ctl);
    if (values < count || values > all.size() || mixer_ctl_get_array(ctl, all.data(), values) != 0) {
        LOG(ERROR) << "cannot read " << name;
        return {};
    }
    all.resize(count);
    return all;
}

// Play silence until both speakers have a result.
bool measure(struct mixer* mixer) {
    const struct pcm_config config = {
            .channels = 2, .rate = 48000, .period_size = 960, .period_count = 4,
            .format = PCM_FORMAT_S16_LE};
    if (!set(mixer, "Speaker Protection Calibrate", "1")) return false;
    Pcm pcm(pcm_open(0, 0, PCM_OUT, &config), pcm_close);
    if (pcm == nullptr || !pcm_is_ready(pcm.get())) {
        LOG(ERROR) << "cannot play: " << pcm_get_error(pcm.get());
        return false;
    }
    const std::vector<int16_t> silence(config.period_size * config.channels);
    std::vector<long> last;
    for (unsigned int i = 0; i < kSeconds * config.rate / config.period_size; i++) {
        if (pcm_writei(pcm.get(), silence.data(), config.period_size) < 0) {
            LOG(ERROR) << "playing stopped: " << pcm_get_error(pcm.get());
            return false;
        }
        if (i % 10 != 9) continue;
        const auto state = get(mixer, "Speaker Protection Calibration State", 2);
        if (state.empty()) return false;
        if (state != last) LOG(INFO) << "state " << state[0] << " " << state[1];
        last = state;
        if (state[0] == kSuccess && state[1] == kSuccess) return true;
        for (long s : state) {
            if (s == kFailed || s == kTimedOut) return false;
        }
    }
    LOG(ERROR) << "no result";
    return false;
}

bool calibrate() {
    Mixer mixer(mixer_open(0), mixer_close);
    if (mixer == nullptr) return false;
    const auto degrees = get(mixer.get(), "Speaker Protection T0", 2);
    if (degrees.empty()) return false;
    LOG(INFO) << "amplifiers at " << degrees[0] / 64 << " and " << degrees[1] / 64 << " degrees";
    for (long t : degrees) {
        if (t <= 0 || t > kMaxDegrees * 64) return false;
    }
    for (const auto& [name, value] : kBroncoControls) {
        const std::string control = name;
        // The gain at which the test tone is strong enough, +15 dB. Playback stays
        // 6 dB lower in the digital part, above that the speakers distort.
        std::string level = value;
        if (control == "SpkrLeft PA Volume" || control == "SpkrRight PA Volume") {
            level = "27";
        } else if (control == "WSA_RX0 Digital Volume" || control == "WSA_RX1 Digital Volume") {
            level = "84";
        }
        if (!set(mixer.get(), name, level)) return false;
    }
    if (!measure(mixer.get())) return false;
    const auto r0t0 = get(mixer.get(), "Speaker Protection R0T0", 4);
    if (r0t0.empty() || std::any_of(r0t0.begin(), r0t0.end(), [](long v) { return v <= 0; })) {
        return false;
    }
    std::string text;
    for (long v : r0t0) text += std::to_string(v) + " ";
    text.back() = '\n';
    const std::string temporary = std::string(kFile) + ".new";
    if (!android::base::WriteStringToFile(text, temporary, 0640, getuid(), getgid()) ||
        rename(temporary.c_str(), kFile) != 0) {
        PLOG(ERROR) << "cannot store the result";
        return false;
    }
    LOG(INFO) << "stored " << text;
    return true;
}

}  // namespace

int main() {
    if (access(kFile, F_OK) == 0) return 0;
    if (calibrate()) return 0;
    LOG(WARNING) << "not calibrated, the speakers stay quiet until the next start";
    return 1;
}
