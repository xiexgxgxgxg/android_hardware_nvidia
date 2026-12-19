// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "PiscesAccel"
#include <hardware/sensors.h>
#include <log/log.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>

namespace {
constexpr int kHandle = 1;
constexpr int64_t kPeriod = 20000000;
constexpr float kScale = GRAVITY_EARTH / 16384.0f;
const sensor_t sensor = {
    .name = "MPU6050 Accelerometer", .vendor = "InvenSense", .version = 1,
    .handle = kHandle, .type = SENSOR_TYPE_ACCELEROMETER, .maxRange = 2 * GRAVITY_EARTH,
    .resolution = kScale, .power = 0.5f, .minDelay = 20000,
    .stringType = SENSOR_STRING_TYPE_ACCELEROMETER, .requiredPermission = "",
    .maxDelay = 200000, .flags = SENSOR_FLAG_CONTINUOUS_MODE,
};

int writeAttr(const char* attr, const char* value) {
    std::string path = std::string("/sys/bus/iio/devices/iio:device1/") + attr;
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        const int error = errno;
        ALOGE("open %s: %s", attr, strerror(error));
        return -error;
    }
    const ssize_t size = strlen(value);
    ssize_t result = TEMP_FAILURE_RETRY(write(fd, value, size));
    int rc = result == size ? 0 : (result < 0 ? -errno : -EIO);
    if (rc) ALOGE("write %s=%s: %s", attr, value, strerror(-rc));
    close(fd);
    return rc;
}

// The pisces board registers the Palmas ADC first and the MPU6050 second.
// XYZ are signed little-endian samples followed by an aligned IIO timestamp.
struct Sample { int16_t x, y, z, padding; int64_t time; };
static_assert(sizeof(Sample) == 16);
struct Device {
    sensors_poll_device_1_t api{};
    std::mutex lock;
    int data = -1, wake = -1;
    bool active = false;
    unsigned flushes = 0;
    int64_t period = kPeriod, last = 0;
    void notify() { eventfd_write(wake, 1); }
    int enable(bool on) {
        if (on == active) return 0;
        if (!on) {
            int rc = writeAttr("buffer/enable", "0");
            if (rc) return rc;
            writeAttr("power_state", "0");
        } else {
            // inv_mpu rejects buffer activation while the chip is asleep.
            int rc = writeAttr("power_state", "1");
            if (rc) return rc;
            rc = writeAttr("buffer/length", "64");
            for (const char* axis : {"in_accel_x_en", "in_accel_y_en", "in_accel_z_en"}) {
                if (!rc) rc = writeAttr((std::string("scan_elements/") + axis).c_str(), "1");
            }
            if (!rc) rc = writeAttr("buffer/enable", "1");
            if (rc) {
                writeAttr("power_state", "0");
                return rc;
            }
        }
        active = on;
        last = 0;
        notify();
        return 0;
    }
};
int activate(sensors_poll_device_t* api, int handle, int on) {
    if (handle != kHandle) return -EINVAL;
    auto* d = reinterpret_cast<Device*>(api);
    std::lock_guard<std::mutex> guard(d->lock);
    return d->enable(on);
}
int delay(sensors_poll_device_t* api, int handle, int64_t ns) {
    if (handle != kHandle || ns < 0) return -EINVAL;
    auto* d = reinterpret_cast<Device*>(api);
    std::lock_guard<std::mutex> guard(d->lock);
    d->period = std::max(kPeriod, ns);
    return 0;
}
int pollEvents(sensors_poll_device_t* api, sensors_event_t* events, int count) {
    if (count < 1) return -EINVAL;
    auto* d = reinterpret_cast<Device*>(api);
    for (;;) {
        pollfd fds[] = {{d->wake, POLLIN, 0}, {-1, POLLIN, 0}};
        {
            std::lock_guard<std::mutex> guard(d->lock);
            if (d->flushes) {
                --d->flushes;
                *events = {};
                events->version = META_DATA_VERSION;
                events->type = SENSOR_TYPE_META_DATA;
                events->meta_data.what = META_DATA_FLUSH_COMPLETE;
                events->meta_data.sensor = kHandle;
                return 1;
            }
            if (d->active) fds[1].fd = d->data;
        }
        if (TEMP_FAILURE_RETRY(poll(fds, 2, -1)) < 0) return -errno;
        if (fds[0].revents) { eventfd_t v; eventfd_read(d->wake, &v); continue; }
        std::lock_guard<std::mutex> guard(d->lock);
        if (!d->active) continue;
        Sample sample;
        ssize_t size = TEMP_FAILURE_RETRY(read(d->data, &sample, sizeof(sample)));
        if (size < 0 && errno == EAGAIN) continue;
        if (size != sizeof(sample)) return size < 0 ? -errno : -EIO;
        timespec now;
        clock_gettime(CLOCK_BOOTTIME, &now);
        int64_t ns = now.tv_sec * 1000000000LL + now.tv_nsec;
        if (d->last && ns - d->last + 2000000 < d->period) continue;
        d->last = ns;
        *events = {};
        events->version = sizeof(*events);
        events->sensor = kHandle;
        events->type = SENSOR_TYPE_ACCELEROMETER;
        events->timestamp = ns;
        events->acceleration.x = sample.x * kScale;
        events->acceleration.y = sample.y * kScale;
        events->acceleration.z = sample.z * kScale;
        events->acceleration.status = SENSOR_STATUS_ACCURACY_MEDIUM;
        return 1;
    }
}
int openDevice(const hw_module_t* module, const char*, hw_device_t** out) {
    auto* d = new Device;
    d->data = open("/dev/iio:device1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    d->wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (d->data < 0 || d->wake < 0) {
        if (d->data >= 0) close(d->data);
        if (d->wake >= 0) close(d->wake);
        delete d;
        return -ENODEV;
    }
    if (!writeAttr("buffer/enable", "0")) writeAttr("power_state", "0");
    d->api.common.tag = HARDWARE_DEVICE_TAG;
    d->api.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    d->api.common.module = const_cast<hw_module_t*>(module);
    d->api.common.close = [](hw_device_t* dev) {
        auto* d = reinterpret_cast<Device*>(dev);
        d->enable(false);
        close(d->data);
        close(d->wake);
        delete d;
        return 0;
    };
    d->api.activate = activate;
    d->api.setDelay = delay;
    d->api.poll = pollEvents;
    d->api.batch = [](sensors_poll_device_1_t* api, int handle, int flags, int64_t ns, int64_t) {
        if (flags & SENSORS_BATCH_DRY_RUN) return handle == kHandle ? 0 : -EINVAL;
        return delay(&api->v0, handle, ns);
    };
    d->api.flush = [](sensors_poll_device_1_t* api, int handle) {
        auto* d = reinterpret_cast<Device*>(api);
        std::lock_guard<std::mutex> guard(d->lock);
        if (!d->active || handle != kHandle) return -EINVAL;
        ++d->flushes;
        d->notify();
        return 0;
    };
    *out = &d->api.common;
    return 0;
}
hw_module_methods_t methods = { .open = openDevice };
}
sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = { .tag = HARDWARE_MODULE_TAG, .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION, .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "Pisces MPU6050", .author = "LineageOS", .methods = &methods },
    .get_sensors_list = [](sensors_module_t*, const sensor_t** list) { *list = &sensor; return 1; },
};
