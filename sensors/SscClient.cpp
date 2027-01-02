// Sockets and message formats of the sensor processor, see SscClient.h. A sensor gets power only
// after an enable request, which Android causes by using it.

#include "SscClient.h"

#include <cmath>
#include <errno.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <android-base/unique_fd.h>
#include <log/log.h>

namespace aidl::android::hardware::sensors {

namespace {

bool isState(int32_t handle) {
    return handle == SscClient::FLAT_UP || handle == SscClient::FLAT_DOWN ||
           handle == SscClient::STOWED;
}

bool isVector(int32_t handle) {
    return handle == SscClient::ACCEL || handle == SscClient::GYRO || handle == SscClient::MAG;
}

constexpr int kAfQrtr = 42;            // AF_QIPCRTR (libqrtr-glib, kernel)
constexpr uint32_t kQrtrPortCtrl = 0xfffffffeu;   // QRTR_PORT_CTRL
constexpr uint32_t kQrtrTypeNewServer = 4;
constexpr uint32_t kQrtrTypeNewLookup = 10;

constexpr uint32_t kSscService = 0x190;
constexpr uint16_t kQmiControlMsg = 0x20;
constexpr uint16_t kQmiReportSmall = 0x21;
constexpr uint16_t kQmiReportLarge = 0x22;
constexpr uint8_t kQmiRequest = 0x00;
constexpr uint8_t kQmiIndication = 0x04;

constexpr uint32_t kMsgGetAttributes = 1;
constexpr uint32_t kMsgAttributesResponse = 128;
constexpr uint32_t kMsgDisable = 10;
constexpr uint32_t kMsgDiscover = 512;
constexpr uint32_t kMsgEnableContinuous = 513;
constexpr uint32_t kMsgEnableReport = 514;
constexpr uint32_t kMsgDiscoverResponse = 768;
constexpr uint32_t kMsgSample = 0x401;         // accel/light/mag/gyro/rotv
constexpr uint32_t kMsgSampleProximity = 0x301;
constexpr uint32_t kMsgGesture = 0x304;        // stowed, chop, twist
constexpr uint32_t kMsgFlatUp = 0x1ca;
constexpr uint32_t kMsgFlatDown = 0x1cb;

// The sensor that answers which sensors there are.
constexpr uint64_t kRegistryUid = 0xABABABABABABABABull;

// ---------------------------------------------------------------- protobuf
// The few parts of protobuf (proto2) that the messages use.

enum WireType : uint32_t { kVarint = 0, kFixed64 = 1, kLengthDelimited = 2, kFixed32 = 5 };

void putVarint(std::vector<uint8_t>& out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back((v & 0x7f) | 0x80);
        v >>= 7;
    }
    out.push_back(v);
}

void putKey(std::vector<uint8_t>& out, uint32_t id, WireType wt) {
    putVarint(out, (id << 3) | wt);
}

void putFixed32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; i++) out.push_back((v >> (8 * i)) & 0xff);
}

void putFixed64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; i++) out.push_back((v >> (8 * i)) & 0xff);
}

void putFloat(std::vector<uint8_t>& out, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    putFixed32(out, v);
}

void putBytes(std::vector<uint8_t>& out, uint32_t id, const std::vector<uint8_t>& v) {
    putKey(out, id, kLengthDelimited);
    putVarint(out, v.size());
    out.insert(out.end(), v.begin(), v.end());
}

void putString(std::vector<uint8_t>& out, uint32_t id, const std::string& s) {
    putKey(out, id, kLengthDelimited);
    putVarint(out, s.size());
    out.insert(out.end(), s.begin(), s.end());
}

void putBool(std::vector<uint8_t>& out, uint32_t id, bool b) {
    putKey(out, id, kVarint);
    putVarint(out, b ? 1 : 0);
}

void putMessage(std::vector<uint8_t>& out, uint32_t id, const std::vector<uint8_t>& m) {
    putBytes(out, id, m);
}

struct Field {
    uint32_t id;
    WireType wt;
    uint64_t varint = 0;                  // kVarint
    uint32_t fixed32 = 0;                 // kFixed32
    uint64_t fixed64 = 0;                  // kFixed64
    const uint8_t* bytes = nullptr;       // kLengthDelimited
    size_t len = 0;
};

// Returns false when the buffer is exhausted or malformed.
bool nextField(const uint8_t*& p, const uint8_t* end, Field& f) {
    uint64_t key = 0;
    int shift = 0;
    while (p < end && shift < 70) {
        key |= (uint64_t)(*p & 0x7f) << shift;
        shift += 7;
        if (!(*p++ & 0x80)) break;
    }
    if (p >= end && shift >= 70) return false;
    f.id = key >> 3;
    f.wt = (WireType)(key & 7);
    switch (f.wt) {
        case kVarint: {
            f.varint = 0;
            shift = 0;
            while (p < end && shift < 70) {
                f.varint |= (uint64_t)(*p & 0x7f) << shift;
                shift += 7;
                if (!(*p++ & 0x80)) return true;
            }
            return false;
        }
        case kFixed64:
            if (end - p < 8) return false;
            f.fixed64 = 0;
            for (int i = 0; i < 8; i++) f.fixed64 |= (uint64_t)p[i] << (8 * i);
            p += 8;
            return true;
        case kLengthDelimited: {
            uint64_t n = 0;
            shift = 0;
            while (p < end && shift < 70) {
                n |= (uint64_t)(*p & 0x7f) << shift;
                shift += 7;
                if (!(*p++ & 0x80)) break;
            }
            if ((size_t)(end - p) < n) return false;
            f.bytes = p;
            f.len = n;
            p += n;
            return true;
        }
        case kFixed32:
            if (end - p < 4) return false;
            f.fixed32 = 0;
            for (int i = 0; i < 4; i++) f.fixed32 |= (uint32_t)p[i] << (8 * i);
            p += 4;
            return true;
        default:
            return false;
    }
}

float fieldAsFloat(const Field& f) {
    if (f.wt == kFixed32) {
        float v;
        memcpy(&v, &f.fixed32, 4);
        return v;
    }
    return 0;
}

// ---------------------------------------------------------------- messages

std::vector<uint8_t> buildUid(uint64_t high, uint64_t low) {
    std::vector<uint8_t> m;
    putKey(m, 1, kFixed64);  // SscUid.low = 1
    putFixed64(m, low);
    putKey(m, 2, kFixed64);  // SscUid.high = 2
    putFixed64(m, high);
    return m;
}

// SscClientRequest { uid=1, msg_id=2 (fixed32), config=3, request=4 }
// SscClientRequestBody { unknown=1 (bytes), msg=2 (bytes), is_passive=3 (bool) }
std::vector<uint8_t> buildClientRequest(uint64_t uidHigh, uint64_t uidLow, uint32_t msgId,
                                        const std::vector<uint8_t>& inner) {
    std::vector<uint8_t> body;
    if (!inner.empty()) putBytes(body, 2, inner);  // msg

    std::vector<uint8_t> req;
    putMessage(req, 1, buildUid(uidHigh, uidLow));
    putKey(req, 2, kFixed32);
    putFixed32(req, msgId);
    std::vector<uint8_t> config;  // required, or the SLPI ignores the request
    putKey(config, 1, kVarint);   // processor = 1 (application processor)
    putVarint(config, 1);
    putKey(config, 2, kVarint);   // suspend_mode = 0
    putVarint(config, 0);
    putMessage(req, 3, config);
    putMessage(req, 4, body);
    return req;
}

std::vector<uint8_t> buildSuidRequest(const std::string& dataType) {
    std::vector<uint8_t> m;
    putString(m, 1, dataType);       // data_type
    putBool(m, 2, true);             // enable_updates
    putBool(m, 3, false);            // only_default_values
    return m;
}

std::vector<uint8_t> buildAttrRequest() {
    std::vector<uint8_t> m;
    putBool(m, 2, true);             // enable_updates (field 2; field 1 absent)
    return m;
}

std::vector<uint8_t> buildEnableConfig(float sampleRateHz) {
    std::vector<uint8_t> m;
    putKey(m, 1, kFixed32);          // sample_rate (float)
    putFloat(m, sampleRateHz);
    return m;
}

// -------------------------------------------------------------------- QMI

void qmiHeader(std::vector<uint8_t>& out, uint8_t type, uint16_t txn, uint16_t msgId) {
    out.push_back(type);
    out.push_back(txn & 0xff);
    out.push_back(txn >> 8);
    out.push_back(msgId & 0xff);
    out.push_back(msgId >> 8);
    out.push_back(0);  // length patched by qmiFinish
    out.push_back(0);
}

void qmiTlvInt(std::vector<uint8_t>& out, uint8_t tlvId, const std::vector<uint8_t>& value) {
    out.push_back(tlvId);
    out.push_back(value.size() & 0xff);
    out.push_back(value.size() >> 8);
    out.insert(out.end(), value.begin(), value.end());
}

// Array TLV: value is prefixed with a uint16 element byte count (libssc
// qmi.py ValueType.ARRAY).
void qmiTlvArray(std::vector<uint8_t>& out, uint8_t tlvId, const std::vector<uint8_t>& value) {
    out.push_back(tlvId);
    uint16_t n = value.size() + 2;
    out.push_back(n & 0xff);
    out.push_back(n >> 8);
    out.push_back(value.size() & 0xff);
    out.push_back(value.size() >> 8);
    out.insert(out.end(), value.begin(), value.end());
}

void qmiFinish(std::vector<uint8_t>& out) {
    uint16_t len = out.size() - 7;
    out[5] = len & 0xff;
    out[6] = len >> 8;
}

struct sockaddr_qrtr_local {
    uint16_t family;
    uint16_t pad;
    uint32_t node;
    uint32_t port;
};

}  // namespace

SscClient::~SscClient() {
    stop();
}

void SscClient::stop() {
    mStop = true;
    if (mFd >= 0) {
        shutdown(mFd, SHUT_RDWR);
    }
    if (mReader.joinable()) mReader.join();
    if (mFd >= 0) {
        close(mFd);
        mFd = -1;
    }
}

bool SscClient::lookupService(uint32_t service, uint32_t* node, uint32_t* port) {
    // NEW_LOOKUP to the in-kernel name service (net/qrtr/ns.c).
    uint8_t pkt[20] = {};
    uint32_t cmd = kQrtrTypeNewLookup;
    memcpy(pkt + 0, &cmd, 4);
    memcpy(pkt + 4, &service, 4);
    // Instance 0 matches every instance.

    // The name service of our own node, as libqrtr does. A broadcast would
    // also go to every DSP and can block.
    sockaddr_qrtr_local to = {};
    socklen_t toLen = sizeof(to);
    if (getsockname(mFd, (struct sockaddr*)&to, &toLen) < 0) return false;
    to.port = kQrtrPortCtrl;
    if (sendto(mFd, pkt, sizeof(pkt), 0, (struct sockaddr*)&to, sizeof(to)) < 0) {
        ALOGE("ssc: lookup sendto: %s", strerror(errno));
        return false;
    }

    // NEW_SERVER replies; an all-zero server entry ends the listing.
    for (int i = 0; i < 16; i++) {
        uint8_t buf[256];
        ssize_t n = recv(mFd, buf, sizeof(buf), 0);
        if (n < 20) continue;
        uint32_t rcmd, rservice, rnode, rport;
        memcpy(&rcmd, buf + 0, 4);
        memcpy(&rservice, buf + 4, 4);
        memcpy(&rnode, buf + 12, 4);
        memcpy(&rport, buf + 16, 4);
        if (rcmd != kQrtrTypeNewServer) continue;
        if (rnode == 0 && rport == 0) break;  // end of listing
        if (rservice == service) {
            *node = rnode;
            *port = rport;
            return true;
        }
    }
    return false;
}

bool SscClient::sendRequest(uint64_t uidHigh, uint64_t uidLow, uint32_t msgId,
                            const std::vector<uint8_t>& innerMsg) {
    std::vector<uint8_t> payload = buildClientRequest(uidHigh, uidLow, msgId, innerMsg);

    std::vector<uint8_t> out;
    qmiHeader(out, kQmiRequest, mTxn++, kQmiControlMsg);
    qmiTlvInt(out, 0x10, {1});  // report type: 1 = large
    qmiTlvArray(out, 0x01, payload);
    qmiFinish(out);

    sockaddr_qrtr_local to = {};
    to.family = kAfQrtr;
    to.node = mNode;
    to.port = mPort;
    if (sendto(mFd, out.data(), out.size(), 0, (struct sockaddr*)&to, sizeof(to)) < 0) {
        ALOGE("ssc: sendto: %s", strerror(errno));
        return false;
    }
    return true;
}

bool SscClient::discover(Sensor& sensor) {
    // Addressed to the registry SUID; the response carries the real SUID.
    if (!sendRequest(kRegistryUid, kRegistryUid, kMsgDiscover, buildSuidRequest(sensor.dataType))) {
        return false;
    }
    // The response arrives on the reader thread; connect() waits on the
    // discovered flag, for up to two seconds.
    for (int i = 0; i < 20 && !mStop; i++) {
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (sensor.discovered) return true;
        }
        usleep(100 * 1000);
    }
    return false;
}

bool SscClient::readAttributes(Sensor& sensor) {
    // The answer is only logged: what its numbers mean is not known. enable() uses fixed rates.
    return sendRequest(sensor.uidHigh, sensor.uidLow, kMsgGetAttributes, buildAttrRequest());
}

void SscClient::connect() {
    mFd = socket(kAfQrtr, SOCK_DGRAM, 0);
    if (mFd < 0) {
        ALOGE("ssc: socket(AF_QIPCRTR): %s", strerror(errno));
        return;
    }
    // The service appears only once the SLPI is up and hexagonrpcd serves it,
    // which can take over 20 s. Keep asking, without blocking forever.
    struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(mFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    while (!mStop && !lookupService(kSscService, &mNode, &mPort)) sleep(2);
    if (mStop) return;
    ALOGI("ssc: SSC service at node %u port %u", mNode, mPort);

    mReader = std::thread([this] { readerLoop(); });

    // The sensors may register some time after the service itself.
    for (int round = 0; round < 30 && !mStop; round++) {
        bool missing = false;
        for (auto& [handle, sensor] : mSensors) {
            {
                std::lock_guard<std::mutex> lock(mLock);
                if (sensor.discovered) continue;
            }
            if (mStop || !discover(sensor)) missing = true;
        }
        if (!missing) return;
    }
    ALOGW("ssc: not every sensor was found");
}

bool SscClient::sendEnable(int32_t handle, const Sensor& s) {
    const uint32_t msgId = isVector(handle) ? kMsgEnableContinuous : kMsgEnableReport;
    return sendRequest(s.uidHigh, s.uidLow, msgId,
                       isVector(handle) ? buildEnableConfig(s.sampleRateHz) : std::vector<uint8_t>{});
}

bool SscClient::enable(int32_t handle, bool on) {
    std::lock_guard<std::mutex> lock(mLock);
    auto it = mSensors.find(handle);
    if (it == mSensors.end()) return false;
    Sensor& s = it->second;
    if (s.discovered) {
        bool ok = on ? sendEnable(handle, s) : sendRequest(s.uidHigh, s.uidLow, kMsgDisable, {});
        if (!ok) return false;
    }
    s.enabled = on;
    return true;
}

bool SscClient::isEnabled(int32_t handle) {
    std::lock_guard<std::mutex> lock(mLock);
    auto it = mSensors.find(handle);
    return it != mSensors.end() && it->second.enabled;
}

bool SscClient::setRate(int32_t handle, int64_t periodNs) {
    std::lock_guard<std::mutex> lock(mLock);
    auto it = mSensors.find(handle);
    if (it == mSensors.end() || periodNs <= 0) return false;
    Sensor& s = it->second;
    s.sampleRateHz = 1e9f / periodNs;
    if (!s.enabled || !s.discovered) return true;
    return sendEnable(handle, s);
}

void SscClient::readerLoop() {
    // EPOLLWAKEUP: the phone stays awake from the arrival of a message until it is passed on.
    ::android::base::unique_fd epoll(epoll_create1(EPOLL_CLOEXEC));
    struct epoll_event event = {.events = EPOLLIN | EPOLLWAKEUP};
    if (epoll_ctl(epoll.get(), EPOLL_CTL_ADD, mFd, &event) < 0) {
        ALOGE("ssc: epoll: %s", strerror(errno));
        return;
    }
    while (!mStop) {
        uint8_t buf[4096];
        // A blocking recv() on a QRTR socket holds the socket lock, so no
        // request could be sent meanwhile. Wait in epoll_wait() instead.
        if (epoll_wait(epoll.get(), &event, 1, 500) == 0) continue;
        ssize_t n = recv(mFd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) {
            if (mStop) break;
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            ALOGE("ssc: recv: %s", strerror(errno));
            break;
        }
        handleIndication(buf, n);
    }
}

void SscClient::handleIndication(const uint8_t* data, size_t len) {
    if (len < 7) return;
    uint8_t type = data[0];
    uint16_t msgId = data[3] | (data[4] << 8);
    if (type != kQmiIndication || (msgId != kQmiReportSmall && msgId != kQmiReportLarge)) return;

    // Walk TLVs, find the data TLV (0x02, array: uint16 length prefix).
    const uint8_t* p = data + 7;
    const uint8_t* end = data + len;
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    while (p + 3 <= end) {
        uint8_t tlvId = p[0];
        uint16_t tlvLen = p[1] | (p[2] << 8);
        p += 3;
        if (p + tlvLen > end) break;
        if (tlvId == 0x02 && tlvLen >= 2) {
            payload = p + 2;
            payloadLen = tlvLen - 2;
        }
        p += tlvLen;
    }
    if (!payload) return;

    // SscClientResponse { uid=1 (msg), response=2 (repeated msg) }
    const uint8_t* q = payload;
    const uint8_t* qend = payload + payloadLen;
    uint64_t uidHigh = 0, uidLow = 0;
    Field f;
    while (q < qend && nextField(q, qend, f)) {
        if (f.id == 1 && f.wt == kLengthDelimited) {
            // SscUid { low=1 fixed64, high=2 fixed64 }
            const uint8_t* u = f.bytes;
            const uint8_t* uend = f.bytes + f.len;
            Field uf;
            while (u < uend && nextField(u, uend, uf)) {
                if (uf.id == 1 && uf.wt == kFixed64) uidLow = uf.fixed64;
                if (uf.id == 2 && uf.wt == kFixed64) uidHigh = uf.fixed64;
            }
        } else if (f.id == 2 && f.wt == kLengthDelimited) {
            // SscClientResponseBody { msg_id=1 fixed32, timestamp=2 fixed64, msg=3 bytes }
            const uint8_t* b = f.bytes;
            const uint8_t* bend = f.bytes + f.len;
            uint32_t bodyMsgId = 0;
            const uint8_t* inner = nullptr;
            size_t innerLen = 0;
            Field bf;
            while (b < bend && nextField(b, bend, bf)) {
                if (bf.id == 1 && bf.wt == kFixed32) bodyMsgId = bf.fixed32;
                if (bf.id == 3 && bf.wt == kLengthDelimited) {
                    inner = bf.bytes;
                    innerLen = bf.len;
                }
            }
            if (!inner) continue;

            if (bodyMsgId == kMsgDiscoverResponse) {
                // SscSuidResponse { data_type=1 string, uid=2 repeated msg }.
                // The outer UID is the registry SUID; the discovered sensor
                // SUID is inside, matched by its data_type string.
                const uint8_t* s = inner;
                const uint8_t* send = inner + innerLen;
                std::string dataType;
                uint64_t hi = 0, lo = 0;
                Field sf;
                while (s < send && nextField(s, send, sf)) {
                    if (sf.id == 1 && sf.wt == kLengthDelimited) {
                        dataType.assign((const char*)sf.bytes, sf.len);
                    } else if (sf.id == 2 && sf.wt == kLengthDelimited && hi == 0 && lo == 0) {
                        const uint8_t* u = sf.bytes;
                        const uint8_t* uend = sf.bytes + sf.len;
                        Field uf;
                        while (u < uend && nextField(u, uend, uf)) {
                            if (uf.id == 1 && uf.wt == kFixed64) lo = uf.fixed64;
                            if (uf.id == 2 && uf.wt == kFixed64) hi = uf.fixed64;
                        }
                    }
                }
                // An empty list means the sensor is not registered yet.
                if (hi == 0 && lo == 0) continue;
                std::lock_guard<std::mutex> lock(mLock);
                for (auto& [handle, sensor] : mSensors) {
                    if (!sensor.discovered && sensor.dataType == dataType) {
                        sensor.uidHigh = hi;
                        sensor.uidLow = lo;
                        sensor.discovered = true;
                        // Replies can arrive after discover() times out.
                        readAttributes(sensor);
                        if (sensor.enabled) sendEnable(handle, sensor);
                        ALOGI("ssc: discovered %s uid %llx %llx", sensor.dataType.c_str(),
                              (unsigned long long)hi, (unsigned long long)lo);
                        break;
                    }
                }
                continue;
            }

            if (bodyMsgId == kMsgAttributesResponse) {
                ALOGI("ssc: attributes response for uid %llx %llx (%zu bytes)",
                      (unsigned long long)uidHigh, (unsigned long long)uidLow, innerLen);
                continue;
            }

            if (bodyMsgId != kMsgSample && bodyMsgId != kMsgSampleProximity &&
                bodyMsgId != kMsgGesture && bodyMsgId != kMsgFlatUp && bodyMsgId != kMsgFlatDown)
                continue;

            // Sample: dispatch by UID to the matching sensor.
            int32_t handle = -1;
            {
                std::lock_guard<std::mutex> lock(mLock);
                for (auto& [h, sensor] : mSensors) {
                    if (sensor.discovered && sensor.enabled &&
                        sensor.uidHigh == uidHigh && sensor.uidLow == uidLow) {
                        handle = h;
                        break;
                    }
                }
            }
            if (handle < 0 || !mCallback) continue;

            SscSample sample;
            const uint8_t* s = inner;
            const uint8_t* send2 = inner + innerLen;
            Field sf;
            float v[3] = {0, 0, 0};
            int idx = 0;
            while (s < send2 && nextField(s, send2, sf)) {
                if (isVector(handle) && sf.id == 1) {
                    // repeated vector components: packed (wt 2) or not (wt 5)
                    if (sf.wt == kLengthDelimited) {
                        for (size_t i = 0; i + 4 <= sf.len && idx < 3; i += 4) {
                            uint32_t raw;
                            memcpy(&raw, sf.bytes + i, 4);
                            memcpy(&v[idx++], &raw, 4);
                        }
                    } else if (sf.wt == kFixed32 && idx < 3) {
                        v[idx++] = fieldAsFloat(sf);
                    }
                    sample.x = v[0];
                    sample.y = v[1];
                    sample.z = v[2];
                } else if (handle == LIGHT && sf.id == 1) {
                    if (sf.wt == kLengthDelimited && sf.len >= 4) {
                        uint32_t raw;
                        memcpy(&raw, sf.bytes, 4);
                        memcpy(&sample.x, &raw, 4);
                    } else if (sf.wt == kFixed32) {
                        sample.x = fieldAsFloat(sf);
                    }
                } else if (isState(handle) && sf.id == 1) {
                    sample.x = sf.varint != 0;
                } else if (handle == PROXIMITY && sf.id == 1) {
                    sample.accuracy = (int32_t)sf.varint;  // near
                } else if (handle == PROXIMITY && sf.id == 2) {
                    sample.x = (float)(int32_t)sf.varint;   // distance, unit unknown and not used
                } else if (sf.id == 2 && handle != PROXIMITY) {
                    sample.accuracy = (int32_t)sf.varint;
                }
            }
            if (isVector(handle) && (idx != 3 || !std::isfinite(sample.x) ||
                                     !std::isfinite(sample.y) || !std::isfinite(sample.z)))
                continue;
            mCallback(handle, sample);
        }
    }
}

}  // namespace aidl::android::hardware::sensors
