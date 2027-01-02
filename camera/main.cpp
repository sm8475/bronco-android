// SPDX-License-Identifier: Apache-2.0
// Camera provider for a camera3 module: passes calls from the framework's AIDL
// interfaces to libcamera's Android HAL, which is loaded as a plain C module.
#define LOG_TAG "camera-bronco"

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/TorchModeStatus.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/native_handle.h>
#include <dlfcn.h>
#include <fmq/AidlMessageQueue.h>
#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <log/log.h>
#include <unistd.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace aidl::android::hardware::camera::device;
using namespace aidl::android::hardware::camera::provider;
using aidl::android::hardware::camera::common::CameraDeviceStatus;
using aidl::android::hardware::camera::common::CameraResourceCost;
using aidl::android::hardware::camera::common::Status;
using aidl::android::hardware::camera::common::TorchModeStatus;
using aidl::android::hardware::camera::common::VendorTagSection;
using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::common::fmq::MQDescriptor;
using aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using aidl::android::hardware::graphics::common::BufferUsage;
using aidl::android::hardware::graphics::common::Dataspace;
using aidl::android::hardware::graphics::common::PixelFormat;
using ndk::ScopedAStatus;

namespace {

ScopedAStatus error(Status status) {
    return ScopedAStatus::fromServiceSpecificError(static_cast<int>(status));
}

CameraMetadata wrap(const camera_metadata_t* metadata) {
    CameraMetadata out;
    if (metadata) {
        auto* data = reinterpret_cast<const uint8_t*>(metadata);
        out.metadata.assign(data, data + get_camera_metadata_size(metadata));
    }
    return out;
}

native_handle_t* unwrap(const NativeHandle& in) {
    if (in.fds.empty()) return nullptr;
    native_handle_t* handle = native_handle_create(in.fds.size(), in.ints.size());
    if (!handle) return nullptr;
    for (size_t i = 0; i < in.fds.size(); i++) handle->data[i] = dup(in.fds[i].get());
    std::copy(in.ints.begin(), in.ints.end(), handle->data + in.fds.size());
    return handle;
}

int unwrapFence(const NativeHandle& in) {
    return in.fds.empty() ? -1 : dup(in.fds[0].get());
}

struct HandleDeleter {
    void operator()(const native_handle_t* handle) const {
        auto* h = const_cast<native_handle_t*>(handle);
        native_handle_close(h);
        native_handle_delete(h);
    }
};

struct CachedBuffer {
    std::unique_ptr<const native_handle_t, HandleDeleter> owner;
    buffer_handle_t handle;
};

struct HalStreamState : camera3_stream_t {
    int32_t id;
    // Node based, so the module may keep pointers to the handles.
    std::map<int64_t, CachedBuffer> buffers;
};

class Session : public BnCameraDeviceSession, public camera3_callback_ops_t {
  public:
    Session(camera3_device_t* device, std::shared_ptr<ICameraDeviceCallback> callback)
        : camera3_callback_ops_t{}, mDevice(device), mCallback(std::move(callback)) {
        process_capture_result = &Session::onResult;
        camera3_callback_ops_t::notify = &Session::onNotify;
    }
    ~Session() { closeDevice(); }

    bool init() {
        return mRequests.isValid() && mResults.isValid() &&
               mDevice->ops->initialize(mDevice, this) == 0;
    }

    ScopedAStatus close() override {
        closeDevice();
        return ScopedAStatus::ok();
    }

    ScopedAStatus configureStreams(const StreamConfiguration& config,
                                   std::vector<HalStream>* out) override {
        std::lock_guard lock(mLock);
        if (!mDevice) return error(Status::CAMERA_DISCONNECTED);

        std::map<int32_t, std::unique_ptr<HalStreamState>> streams;
        std::vector<camera3_stream_t*> list;
        for (const Stream& s : config.streams) {
            auto stream = std::make_unique<HalStreamState>();
            static_cast<camera3_stream_t&>(*stream) = {};
            stream->id = s.id;
            stream->stream_type = static_cast<int>(s.streamType);
            stream->width = s.width;
            stream->height = s.height;
            stream->format = static_cast<int>(s.format);
            stream->usage = static_cast<uint32_t>(s.usage);
            stream->data_space = static_cast<android_dataspace_t>(s.dataSpace);
            stream->rotation = static_cast<int>(s.rotation);
            list.push_back(stream.get());
            streams[s.id] = std::move(stream);
        }

        camera3_stream_configuration_t c = {};
        c.num_streams = list.size();
        c.streams = list.data();
        c.operation_mode = static_cast<uint32_t>(config.operationMode);
        // The module lets go of the old streams here.
        const int ret = mDevice->ops->configure_streams(mDevice, &c);
        {
            std::lock_guard streamsLock(mStreamsLock);
            mStreams = std::move(streams);
        }
        if (ret) {
            ALOGE("Stream configuration failed: %d", ret);
            return error(ret == -EINVAL ? Status::ILLEGAL_ARGUMENT : Status::INTERNAL_ERROR);
        }

        out->clear();
        for (const Stream& s : config.streams) {
            const camera3_stream_t& stream = *mStreams[s.id];
            HalStream h;
            h.id = s.id;
            h.overrideFormat = s.format;
            h.overrideDataSpace = s.dataSpace;
            if (s.format == PixelFormat::IMPLEMENTATION_DEFINED) {
                h.overrideFormat = PixelFormat::YCBCR_420_888;
                h.overrideDataSpace = Dataspace::BT601_625;
            }
            h.producerUsage = static_cast<BufferUsage>(
                    static_cast<int64_t>(BufferUsage::CAMERA_OUTPUT) |
                    static_cast<int64_t>(BufferUsage::CPU_READ_OFTEN) |
                    static_cast<int64_t>(BufferUsage::CPU_WRITE_OFTEN));
            h.consumerUsage = static_cast<BufferUsage>(0);
            h.maxBuffers = stream.max_buffers;
            out->push_back(std::move(h));
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus configureStreamsV2(const StreamConfiguration& config,
                                     ConfigureStreamsRet* out) override {
        return configureStreams(config, &out->halStreams);
    }

    ScopedAStatus constructDefaultRequestSettings(RequestTemplate type,
                                                  CameraMetadata* out) override {
        std::lock_guard lock(mLock);
        if (!mDevice) return error(Status::CAMERA_DISCONNECTED);
        *out = wrap(mDevice->ops->construct_default_request_settings(mDevice,
                                                                     static_cast<int>(type)));
        return out->metadata.empty() ? error(Status::ILLEGAL_ARGUMENT) : ScopedAStatus::ok();
    }

    ScopedAStatus flush() override {
        // A blocked request holds mLock and may need flush to complete.
        std::lock_guard flushLock(mFlushLock);
        camera3_device_t* device = mDevice;
        if (!device) return error(Status::CAMERA_DISCONNECTED);
        return device->ops->flush(device) ? error(Status::INTERNAL_ERROR) : ScopedAStatus::ok();
    }

    ScopedAStatus getCaptureRequestMetadataQueue(
            MQDescriptor<int8_t, SynchronizedReadWrite>* out) override {
        *out = mRequests.dupeDesc();
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCaptureResultMetadataQueue(
            MQDescriptor<int8_t, SynchronizedReadWrite>* out) override {
        *out = mResults.dupeDesc();
        return ScopedAStatus::ok();
    }

    ScopedAStatus isReconfigurationRequired(const CameraMetadata&, const CameraMetadata&,
                                            bool* out) override {
        *out = false;
        return ScopedAStatus::ok();
    }

    ScopedAStatus processCaptureRequest(const std::vector<CaptureRequest>& requests,
                                        const std::vector<BufferCache>& remove,
                                        int32_t* processed) override {
        std::lock_guard lock(mLock);
        *processed = 0;
        if (!mDevice) return error(Status::CAMERA_DISCONNECTED);

        {
            std::lock_guard streamsLock(mStreamsLock);
            for (const BufferCache& cache : remove) {
                auto it = mStreams.find(cache.streamId);
                if (it != mStreams.end()) it->second->buffers.erase(cache.bufferId);
            }
        }
        for (const CaptureRequest& request : requests) {
            ScopedAStatus status = processOne(request);
            if (!status.isOk()) return status;
            ++*processed;
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus signalStreamFlush(const std::vector<int32_t>&, int32_t) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus switchToOffline(const std::vector<int32_t>&, CameraOfflineSessionInfo*,
                                  std::shared_ptr<ICameraOfflineSession>*) override {
        return error(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus repeatingRequestEnd(int32_t, const std::vector<int32_t>&) override {
        return ScopedAStatus::ok();
    }

  private:
    void closeDevice() {
        std::lock_guard lock(mLock);
        std::lock_guard flushLock(mFlushLock);
        if (!mDevice) return;
        camera3_device_t* device = mDevice;
        device->common.close(&device->common);
        mDevice = nullptr;
    }

    ScopedAStatus processOne(const CaptureRequest& request) {
        if (request.inputBuffer.streamId != -1 || request.outputBuffers.empty())
            return error(Status::ILLEGAL_ARGUMENT);

        std::vector<uint8_t> queued;
        if (request.fmqSettingsSize != 0) {
            if (request.fmqSettingsSize < 0 ||
                static_cast<uint64_t>(request.fmqSettingsSize) > mRequests.availableToRead())
                return error(Status::ILLEGAL_ARGUMENT);
            queued.resize(request.fmqSettingsSize);
            if (!mRequests.read(reinterpret_cast<int8_t*>(queued.data()), queued.size()))
                return error(Status::ILLEGAL_ARGUMENT);
        }
        const auto& settings = queued.empty() ? request.settings.metadata : queued;
        const auto* metadata = reinterpret_cast<const camera_metadata_t*>(settings.data());
        if (!settings.empty()) {
            size_t size = settings.size();
            if (validate_camera_metadata_structure(metadata, &size)) {
                ALOGE("Request %d has invalid settings", request.frameNumber);
                return error(Status::ILLEGAL_ARGUMENT);
            }
        }

        std::vector<camera3_stream_buffer_t> buffers;
        {
            std::lock_guard streamsLock(mStreamsLock);
            for (const StreamBuffer& b : request.outputBuffers) {
                auto it = mStreams.find(b.streamId);
                if (it == mStreams.end()) return error(Status::ILLEGAL_ARGUMENT);
                HalStreamState& stream = *it->second;
                auto cached = stream.buffers.find(b.bufferId);
                if (cached == stream.buffers.end()) {
                    native_handle_t* handle = unwrap(b.buffer);
                    if (!handle) return error(Status::ILLEGAL_ARGUMENT);
                    CachedBuffer buffer;
                    buffer.owner.reset(handle);
                    buffer.handle = handle;
                    cached = stream.buffers.emplace(b.bufferId, std::move(buffer)).first;
                }
                buffers.push_back({
                        .stream = &stream,
                        .buffer = &cached->second.handle,
                        .status = CAMERA3_BUFFER_STATUS_OK,
                        .acquire_fence = -1,
                        .release_fence = -1,
                });
            }
        }
        // Only now, when nothing can fail before the module owns the fences.
        for (size_t i = 0; i < buffers.size(); i++)
            buffers[i].acquire_fence = unwrapFence(request.outputBuffers[i].acquireFence);

        camera3_capture_request_t r = {};
        r.frame_number = request.frameNumber;
        r.settings = settings.empty() ? nullptr : metadata;
        r.num_output_buffers = buffers.size();
        r.output_buffers = buffers.data();
        const int ret = mDevice->ops->process_capture_request(mDevice, &r);
        if (ret) {
            ALOGE("Request %d failed: %d", request.frameNumber, ret);
            return error(ret == -EINVAL ? Status::ILLEGAL_ARGUMENT : Status::INTERNAL_ERROR);
        }
        return ScopedAStatus::ok();
    }

    static void onResult(const camera3_callback_ops_t* ops, const camera3_capture_result_t* r) {
        auto* self = const_cast<Session*>(static_cast<const Session*>(ops));
        std::vector<CaptureResult> results(1);
        CaptureResult& result = results[0];
        result.frameNumber = r->frame_number;
        result.partialResult = r->partial_result;
        result.inputBuffer.streamId = -1;
        {
            std::lock_guard lock(self->mStreamsLock);
            for (uint32_t i = 0; i < r->num_output_buffers; i++) {
                const camera3_stream_buffer_t& b = r->output_buffers[i];
                auto* stream = static_cast<HalStreamState*>(b.stream);
                StreamBuffer out;
                out.streamId = stream->id;
                for (auto& [id, buffer] : stream->buffers)
                    if (&buffer.handle == b.buffer) out.bufferId = id;
                out.status = b.status == CAMERA3_BUFFER_STATUS_OK ? BufferStatus::OK
                                                                  : BufferStatus::ERROR;
                if (b.release_fence >= 0) out.releaseFence.fds.emplace_back(b.release_fence);
                result.outputBuffers.push_back(std::move(out));
            }
        }
        // The metadata and its binder callback must arrive in the same order.
        std::lock_guard resultLock(self->mResultLock);
        if (r->result) {
            size_t size = get_camera_metadata_size(r->result);
            if (self->mResults.write(reinterpret_cast<const int8_t*>(r->result), size))
                result.fmqResultSize = size;
            else
                result.result = wrap(r->result);
        }
        self->mCallback->processCaptureResult(results);
    }

    static void onNotify(const camera3_callback_ops_t* ops, const camera3_notify_msg_t* m) {
        auto* self = const_cast<Session*>(static_cast<const Session*>(ops));
        std::vector<NotifyMsg> messages(1);
        if (m->type == CAMERA3_MSG_SHUTTER) {
            ShutterMsg shutter;
            shutter.frameNumber = m->message.shutter.frame_number;
            shutter.timestamp = m->message.shutter.timestamp;
            shutter.readoutTimestamp = shutter.timestamp;
            messages[0] = std::move(shutter);
        } else {
            ErrorMsg e;
            e.frameNumber = m->message.error.frame_number;
            auto* stream = static_cast<HalStreamState*>(m->message.error.error_stream);
            e.errorStreamId = stream ? stream->id : -1;
            e.errorCode = static_cast<ErrorCode>(m->message.error.error_code);
            messages[0] = std::move(e);
        }
        self->mCallback->notify(messages);
    }

    using MetadataQueue = ::android::AidlMessageQueue<int8_t, SynchronizedReadWrite>;
    static constexpr size_t kQueueSize = 256 * 1024;
    MetadataQueue mRequests{kQueueSize, false};
    MetadataQueue mResults{kQueueSize, false};
    std::mutex mResultLock;
    std::mutex mFlushLock;
    std::mutex mLock;
    camera3_device_t* mDevice;
    const std::shared_ptr<ICameraDeviceCallback> mCallback;
    std::mutex mStreamsLock;
    std::map<int32_t, std::unique_ptr<HalStreamState>> mStreams;
};

class Device : public BnCameraDevice {
  public:
    Device(camera_module_t* module, int id) : mModule(module), mId(id) {}

    ScopedAStatus getCameraCharacteristics(CameraMetadata* out) override {
        camera_info info = {};
        if (mModule->get_camera_info(mId, &info)) return error(Status::INTERNAL_ERROR);
        *out = wrap(info.static_camera_characteristics);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getPhysicalCameraCharacteristics(const std::string&, CameraMetadata*) override {
        return error(Status::ILLEGAL_ARGUMENT);
    }
    ScopedAStatus getResourceCost(CameraResourceCost* out) override {
        // One camera at a time: they share processing time and memory.
        out->resourceCost = 100;
        return ScopedAStatus::ok();
    }
    ScopedAStatus isStreamCombinationSupported(const StreamConfiguration& config,
                                               bool* out) override {
        int blobs = 0;
        *out = !config.streams.empty() && config.streams.size() <= 4;
        for (const Stream& s : config.streams) {
            blobs += s.format == PixelFormat::BLOB;
            if (s.streamType != StreamType::OUTPUT || s.rotation != StreamRotation::ROTATION_0 ||
                !s.physicalCameraId.empty() ||
                (s.format != PixelFormat::BLOB && s.format != PixelFormat::YCBCR_420_888 &&
                 s.format != PixelFormat::IMPLEMENTATION_DEFINED))
                *out = false;
        }
        if (blobs > 1) *out = false;
        return ScopedAStatus::ok();
    }
    ScopedAStatus open(const std::shared_ptr<ICameraDeviceCallback>& callback,
                       std::shared_ptr<ICameraDeviceSession>* out) override {
        if (!callback) return error(Status::ILLEGAL_ARGUMENT);
        std::lock_guard lock(mLock);
        hw_device_t* device = nullptr;
        const int ret = mModule->common.methods->open(&mModule->common,
                                                      std::to_string(mId).c_str(), &device);
        if (ret || !device) {
            ALOGE("Camera %d did not open: %d", mId, ret);
            return error(ret == -EUSERS || ret == -EBUSY ? Status::CAMERA_IN_USE
                                                         : Status::INTERNAL_ERROR);
        }
        auto session = ndk::SharedRefBase::make<Session>(
                reinterpret_cast<camera3_device_t*>(device), callback);
        if (!session->init()) return error(Status::INTERNAL_ERROR);
        *out = session;
        return ScopedAStatus::ok();
    }
    ScopedAStatus openInjectionSession(const std::shared_ptr<ICameraDeviceCallback>&,
                                       std::shared_ptr<ICameraInjectionSession>*) override {
        return error(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus setTorchMode(bool on) override {
        const std::string id = std::to_string(mId);
        const int ret = mModule->set_torch_mode ? mModule->set_torch_mode(id.c_str(), on) : -ENOSYS;
        if (ret == -ENOSYS) return error(Status::OPERATION_NOT_SUPPORTED);
        if (ret) return error(Status::INTERNAL_ERROR);
        if (mTorchChanged) mTorchChanged(on);
        return ScopedAStatus::ok();
    }
    void onTorchChanged(std::function<void(bool)> callback) { mTorchChanged = std::move(callback); }
    ScopedAStatus turnOnTorchWithStrengthLevel(int32_t) override {
        return error(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus getTorchStrengthLevel(int32_t*) override {
        return error(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus constructDefaultRequestSettings(RequestTemplate, CameraMetadata*) override {
        return error(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus isStreamCombinationWithSettingsSupported(const StreamConfiguration& config,
                                                           bool* out) override {
        return isStreamCombinationSupported(config, out);
    }
    ScopedAStatus getSessionCharacteristics(const StreamConfiguration&,
                                            CameraMetadata* out) override {
        return getCameraCharacteristics(out);
    }
    ScopedAStatus warmUp() override { return ScopedAStatus::ok(); }

  private:
    camera_module_t* mModule;
    const int mId;
    std::mutex mLock;
    std::function<void(bool)> mTorchChanged;
};

// Minor version 1 keeps the framework away from features the module lacks.
const std::string kPrefix = "device@1.1/internal/";

class Provider : public BnCameraProvider {
  public:
    explicit Provider(camera_module_t* module) {
        const int count = module->get_number_of_cameras();
        for (int id = 0; id < count; id++) {
            camera_info info = {};
            if (module->get_camera_info(id, &info)) continue;
            const std::string name = kPrefix + std::to_string(id);
            auto device = ndk::SharedRefBase::make<Device>(module, id);
            device->onTorchChanged([this, name](bool on) { torchChanged(name, on); });
            mDevices[name] = device;
        }
        ALOGI("%zu cameras", mDevices.size());
    }

    ScopedAStatus setCallback(const std::shared_ptr<ICameraProviderCallback>& callback) override {
        if (!callback) return error(Status::ILLEGAL_ARGUMENT);
        std::lock_guard lock(mLock);
        mCallback = callback;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getVendorTags(std::vector<VendorTagSection>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCameraIdList(std::vector<std::string>* out) override {
        out->clear();
        for (auto& [name, device] : mDevices) out->push_back(name);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCameraDeviceInterface(const std::string& name,
                                           std::shared_ptr<ICameraDevice>* out) override {
        auto it = mDevices.find(name);
        if (it == mDevices.end()) return error(Status::ILLEGAL_ARGUMENT);
        *out = it->second;
        return ScopedAStatus::ok();
    }
    ScopedAStatus notifyDeviceStateChange(int64_t) override { return ScopedAStatus::ok(); }
    ScopedAStatus getConcurrentCameraIds(
            std::vector<ConcurrentCameraIdCombination>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }
    ScopedAStatus isConcurrentStreamCombinationSupported(
            const std::vector<CameraIdAndStreamCombination>&, bool* out) override {
        *out = false;
        return ScopedAStatus::ok();
    }

  private:
    void torchChanged(const std::string& name, bool on) {
        std::shared_ptr<ICameraProviderCallback> callback;
        {
            std::lock_guard lock(mLock);
            callback = mCallback;
        }
        if (callback)
            callback->torchModeStatusChange(name, on ? TorchModeStatus::AVAILABLE_ON
                                                     : TorchModeStatus::AVAILABLE_OFF);
    }

    std::map<std::string, std::shared_ptr<Device>> mDevices;
    std::mutex mLock;
    std::shared_ptr<ICameraProviderCallback> mCallback;
};

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(6);
    ABinderProcess_startThreadPool();

    camera_module_t* module = nullptr;
    void* library = dlopen("libcamera-hal.so", RTLD_NOW | RTLD_LOCAL);
    if (library) module = static_cast<camera_module_t*>(dlsym(library, HAL_MODULE_INFO_SYM_AS_STR));
    if (!module) ALOGE("The camera module did not load: %s", dlerror());

    static const camera_module_callbacks_t callbacks = {
            .camera_device_status_change = [](const camera_module_callbacks_t*, int, int) {},
            .torch_mode_status_change = [](const camera_module_callbacks_t*, const char*, int) {},
    };
    if (module) {
        // The camera drivers may still be loading.
        for (int i = 0; i < 40 && access("/dev/media0", R_OK | W_OK); i++) usleep(250000);
        if (module->init()) ALOGE("The camera module did not start");
        module->set_callbacks(&callbacks);
    }

    // Register in any case, without cameras if need be: the camera service
    // waits for every provider that the device manifest declares.
    static camera_module_t none = {};
    none.get_number_of_cameras = [] { return 0; };
    auto provider = ndk::SharedRefBase::make<Provider>(module ? module : &none);
    const std::string name = std::string(Provider::descriptor) + "/internal/0";
    if (AServiceManager_addService(provider->asBinder().get(), name.c_str()) != STATUS_OK) {
        ALOGE("Registration failed");
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 1;
}
