// SPDX-License-Identifier: Apache-2.0
//
// The secure world has no file system: its fingerprint app asks Linux to keep
// its encrypted files, over two "listeners" of QSEE. The newer one (GP files)
// is served for one folder. The older one only opens the sensor's factory
// calibration and the name of the panel, for reading: they are not encrypted.

#define LOG_TAG "fingerprint-bronco"

#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <log/log.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

namespace {

struct RegisterRequest {
    uint32_t id;
    int32_t fd;
    uint64_t base;
    uint32_t size, pad;
};
#define REGISTER _IOWR(0x97, 1, struct RegisterRequest)
#define RECEIVE _IO(0x97, 5)
#define RESPOND _IO(0x97, 6)

constexpr uint32_t kFs = 0xa, kGp = 0x7000;
constexpr size_t kFsSize = 0x5000, kGpSize = 0x7e000;

// A request: command, name[256], then for reading and writing the offset, the
// size, whether to keep a backup, and the data; for renaming the new name. An
// answer: command, errno, bytes, data. Longer transfers are cut to kMost, and
// the app asks for the rest.
constexpr size_t kNameSize = 256, kName = 4, kOffset = kName + kNameSize, kCount = kOffset + 4,
                 kData = kCount + 8, kAnswer = 12, kMost = 0x7d000;
static_assert(kData + kMost <= kGpSize);
enum Command : uint32_t { kRead = 0, kWrite = 1, kRemove = 2, kRename = 3, kVersion = 12 };

// The older listener works like the C functions. Requests: command, then
// open: path[256], flags; read: file, size; close: file. Answers: command,
// result; for reading command, data[20000], result.
enum FsCommand : uint32_t { kFsOpen = 0x202, kFsRead = 0x207, kFsClose = 0x209, kFsErrno = 0x21c };
constexpr size_t kFsFlags = 4 + kNameSize, kFsData = 4, kFsDataSize = 20000;

int folder = -1;
std::string folderPath, calibrationPath;
// Where the app expects the calibration
constexpr char kFactory[] = "/mnt/vendor/persist/egis/";
constexpr char kPanelName[] = "/sys/firmware/devicetree/base/chosen/mmi,panel_name";

// The file name in our folder, or nothing for any other place
std::string nameIn(const uint8_t* text) {
    const char* s = reinterpret_cast<const char*>(text);
    const size_t length = strnlen(s, kNameSize);
    const std::string path(s, length);
    // The sensor's own background, the one file without a full path
    if (path == "calibration/et713/bkg.bin") return "bkg.bin";
    if (length == kNameSize || path.rfind(folderPath + "/", 0) != 0) return "";
    const std::string name = path.substr(folderPath.size() + 1);
    return name.empty() || name[0] == '.' || name.find('/') != std::string::npos ? "" : name;
}

// What the older listener may open: the copies of the calibration, and the name
// of the panel from the boot loader
std::string plainFile(const uint8_t* text) {
    const char* s = reinterpret_cast<const char*>(text);
    const std::string path(s, strnlen(s, kNameSize));
    if (path == kPanelName) return path;
    for (const char* name : {"calibration.bin", "calibration.bin.back"}) {
        if (path == std::string(kFactory) + name) return calibrationPath + "/" + name;
    }
    return "";
}

int writeFile(const std::string& name, const uint8_t* data, size_t size, off_t offset) {
    // A file written from its start replaces the old one in one step, so a
    // crash never leaves half a print.
    const std::string part = offset ? name : ".new-" + name;
    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | (offset ? 0 : O_TRUNC);
    const int fd = openat(folder, part.c_str(), flags, 0600);
    if (fd < 0) return errno;
    const ssize_t n = TEMP_FAILURE_RETRY(pwrite(fd, data, size, offset));
    int error = n < 0 ? errno : static_cast<size_t>(n) != size ? EIO : fsync(fd) ? errno : 0;
    close(fd);
    if (!error && !offset && renameat(folder, part.c_str(), folder, name.c_str())) error = errno;
    if (error && !offset) unlinkat(folder, part.c_str(), 0);
    if (!error) fsync(folder);
    return error;
}

void answerGp(uint8_t* buf) {
    uint32_t command, offset, count;
    memcpy(&command, buf, 4);
    memcpy(&offset, buf + kOffset, 4);
    memcpy(&count, buf + kCount, 4);
    uint32_t answer[3] = {command, 0, 0};
    std::vector<uint8_t> data;

    if (command == kVersion) {
        answer[1] = 2;
        memcpy(buf, answer, sizeof(answer));
        return;
    }
    const std::string name = nameIn(buf + kName);
    if (name.empty()) {
        ALOGW("files: %u refused for %.*s", command, static_cast<int>(kNameSize - 1), buf + kName);
        answer[1] = EACCES;
    } else if ((command == kRead || command == kWrite) && offset > INT32_MAX) {
        ALOGE("files: request %u for %u bytes at %u", command, count, offset);
        answer[1] = EINVAL;
    } else if (command == kRead) {
        count = std::min<size_t>(count, kMost);
        const int fd = openat(folder, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            answer[1] = errno;
        } else {
            data.resize(count);
            const ssize_t n = TEMP_FAILURE_RETRY(pread(fd, data.data(), count, offset));
            if (n < 0) {
                answer[1] = errno;
            } else {
                answer[2] = n;
            }
            close(fd);
        }
    } else if (command == kWrite) {
        // Copied first: the secure world can still write to the buffer.
        count = std::min<size_t>(count, kMost);
        data.assign(buf + kData, buf + kData + count);
        answer[1] = writeFile(name, data.data(), count, offset);
        if (!answer[1]) answer[2] = count;
    } else if (command == kRemove) {
        if (unlinkat(folder, name.c_str(), 0) && errno != ENOENT) answer[1] = errno;
        fsync(folder);
    } else if (command == kRename) {
        const std::string to = nameIn(buf + kName + kNameSize);
        if (to.empty()) {
            answer[1] = EACCES;
        } else if (renameat(folder, name.c_str(), folder, to.c_str())) {
            answer[1] = errno;
        }
        fsync(folder);
    } else {
        ALOGW("files: unknown request %u", command);
        answer[1] = ENOSYS;
    }
    // Most reads look for files that are not there yet.
    if (answer[1] && answer[1] != ENOENT) ALOGE("files: request %u: %s", command, strerror(answer[1]));
    memcpy(buf, answer, sizeof(answer));
    if (answer[2] && command == kRead) memcpy(buf + kAnswer, data.data(), answer[2]);
}

void answerFs(uint8_t* buf) {
    static int file = -1;  // the app has one open at a time
    static uint32_t error = 0;
    uint32_t request[3];
    memcpy(request, buf, sizeof(request));
    int32_t result = -1;

    switch (request[0]) {
    case kFsOpen: {
        uint32_t flags;
        memcpy(&flags, buf + kFsFlags, 4);
        const std::string path = plainFile(buf + kName);
        if (path.empty() || (flags & (O_ACCMODE | O_CREAT | O_TRUNC))) {
            ALOGI("files: not opened: %.*s", static_cast<int>(kNameSize - 1), buf + kName);
            error = path.empty() ? ENOENT : EROFS;
            break;
        }
        if (file >= 0) close(file);
        result = file = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (file < 0) error = errno;
        break;
    }
    case kFsRead: {
        std::vector<uint8_t> data(std::min<size_t>(request[2], kFsDataSize));
        if (file < 0 || request[1] != static_cast<uint32_t>(file)) {
            error = EBADF;
        } else {
            result = TEMP_FAILURE_RETRY(read(file, data.data(), data.size()));
            if (result < 0) error = errno;
        }
        if (result > 0) memcpy(buf + kFsData, data.data(), result);
        memcpy(buf + kFsData + kFsDataSize, &result, 4);
        return;
    }
    case kFsClose:
        if (file < 0 || request[1] != static_cast<uint32_t>(file)) {
            error = EBADF;
            break;
        }
        result = close(file);
        file = -1;
        break;
    case kFsErrno:
        result = error;
        break;
    default:
        ALOGW("files: old request 0x%x refused", request[0]);
        error = ENOSYS;
    }
    memcpy(buf + 4, &result, 4);
}

bool serve(uint32_t id, size_t size, void (*answer)(uint8_t*)) {
    const int dev = open("/dev/qseecom", O_RDWR | O_CLOEXEC);
    const int heap = open("/dev/dma_heap/qcom,qseecom", O_RDONLY | O_CLOEXEC);
    struct dma_heap_allocation_data mem = {};
    mem.len = size;
    mem.fd_flags = O_RDWR | O_CLOEXEC;
    if (dev < 0 || heap < 0 || ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &mem)) {
        ALOGE("files: no memory of the secure world: %s", strerror(errno));
        return false;
    }
    close(heap);
    void* buf = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, mem.fd, 0);
    RegisterRequest request = {id, static_cast<int32_t>(mem.fd), reinterpret_cast<uintptr_t>(buf),
                               static_cast<uint32_t>(size), 0};
    if (buf == MAP_FAILED || ioctl(dev, REGISTER, &request)) {
        ALOGE("files: listener 0x%x: %s", id, strerror(errno));
        return false;
    }
    std::thread([=] {
        for (;;) {
            if (TEMP_FAILURE_RETRY(ioctl(dev, RECEIVE))) break;
            answer(static_cast<uint8_t*>(buf));
            if (ioctl(dev, RESPOND)) break;
        }
        // init starts the service again.
        LOG_ALWAYS_FATAL("files: listener 0x%x: %s", id, strerror(errno));
    }).detach();
    return true;
}

}  // namespace

bool serveSecureFiles(const char* path, const char* calibration) {
    folderPath = path;
    calibrationPath = calibration;
    folder = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder < 0) {
        ALOGE("files: %s: %s", path, strerror(errno));
        return false;
    }
    return serve(kFs, kFsSize, answerFs) && serve(kGp, kGpSize, answerGp);
}
