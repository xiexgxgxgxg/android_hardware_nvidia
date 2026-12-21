// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "PiscesSensors"
#include <errno.h>
#include <fcntl.h>
#include <hardware/sensors.h>
#include <linux/input.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include "Calibration.h"

namespace {
enum { ACC = 1, GYR, MAG, BAR, ALS, PROX, END };
constexpr int64_t ms = 1000000;
constexpr float accelScale = GRAVITY_EARTH / 16384.f;
constexpr float gyroScale = 2000.f * 0.01745329252f / 32768.f;
constexpr char iio[] = "/sys/bus/iio/devices/iio:device1/";

sensor_t sensor(int h, const char* name, const char* vendor, int type, const char* str, float range,
                float resolution, float power, int delay, unsigned flags = 0) {
    sensor_t s{};
    s.name = name;
    s.vendor = vendor;
    s.version = 1;
    s.handle = h;
    s.type = type;
    s.maxRange = range;
    s.resolution = resolution;
    s.power = power;
    s.minDelay = delay;
    s.maxDelay = delay ? 200000 : 0;
    s.stringType = str;
    s.requiredPermission = "";
    s.flags = flags;
    return s;
}
const sensor_t sensors[] = {
    sensor(ACC, "MPU6050 Accelerometer", "InvenSense", SENSOR_TYPE_ACCELEROMETER,
           SENSOR_STRING_TYPE_ACCELEROMETER, 2 * GRAVITY_EARTH, accelScale, .5f, 20000),
    sensor(GYR, "MPU6050 Gyroscope", "InvenSense", SENSOR_TYPE_GYROSCOPE,
           SENSOR_STRING_TYPE_GYROSCOPE, 32768 * gyroScale, gyroScale, 3.6f, 20000),
    sensor(MAG, "AK8963 Magnetic Field", "AKM", SENSOR_TYPE_MAGNETIC_FIELD,
           SENSOR_STRING_TYPE_MAGNETIC_FIELD, 4912, .15f, .6f, 20000),
    sensor(BAR, "BMP180 Pressure", "Bosch", SENSOR_TYPE_PRESSURE, SENSOR_STRING_TYPE_PRESSURE, 1100,
           .01f, .7f, 100000),
    sensor(ALS, "ISL29028 Light", "Intersil", SENSOR_TYPE_LIGHT, SENSOR_STRING_TYPE_LIGHT, 21376,
           .326f, .1f, 0, SENSOR_FLAG_ON_CHANGE_MODE),
    sensor(PROX, "ISL29028 Proximity", "Intersil", SENSOR_TYPE_PROXIMITY,
           SENSOR_STRING_TYPE_PROXIMITY, 5, 5, .2f, 0,
           SENSOR_FLAG_ON_CHANGE_MODE | SENSOR_FLAG_WAKE_UP),
};
int64_t now() {
    timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}
int put(const std::string& path, const std::string& val) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    int rc = 0;
    if (fd < 0)
        rc = -errno;
    else {
        ssize_t n = TEMP_FAILURE_RETRY(write(fd, val.data(), val.size()));
        if (n != ssize_t(val.size())) rc = n < 0 ? -errno : -EIO;
        close(fd);
    }
    if (rc) ALOGE("%s=%s: %s", path.c_str(), val.c_str(), strerror(-rc));
    return rc;
}
int mpu(const std::string& attr, bool on) { return put(iio + attr, on ? "1" : "0"); }

// The MPU driver packs gyro first, then acceleration, followed by an
// eight-byte aligned timestamp. Reconfigure only when the scan mask changes.
int configure(bool accel, bool gyro) {
    int rc = mpu("buffer/enable", false);
    if (rc) return rc;
    if (!accel && !gyro) return mpu("power_state", false);
    rc = mpu("power_state", true);
    if (!rc) rc = put(std::string(iio) + "buffer/length", "64");
    for (auto axis : {"x_en", "y_en", "z_en"}) {
        if (!rc) rc = mpu(std::string("scan_elements/in_anglvel_") + axis, gyro);
        if (!rc) rc = mpu(std::string("scan_elements/in_accel_") + axis, accel);
    }
    if (!rc) rc = mpu("buffer/enable", true);
    if (rc) mpu("power_state", false);
    return rc;
}

struct Channel {
    int fd = -1;
    bool active = false;
    int64_t period = 20 * ms, due = 0;
    int previous = -1;
    ~Channel() {
        if (fd >= 0) close(fd);
    }
};
struct Device {
    sensors_poll_device_1_t api{};
    std::mutex lock;
    Channel ch[END];
    int wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    std::deque<sensors_event_t> queue;
    float gain[3]{};
    SphereBias magnet{20, 72, 10, 4}, gravity{9.35f, 10.25f, 1.6f, .28f};
    std::array<float, 3> previousAccel{};
    int still = 0;
    bool measuring = false;
    ~Device() {
        if (wake >= 0) close(wake);
    }
    void notify() { eventfd_write(wake, 1); }
    sensors_event_t& event(int h, int64_t ts) {
        queue.emplace_back();
        auto& e = queue.back();
        e.version = sizeof(e);
        e.sensor = h;
        e.type = sensors[h - 1].type;
        e.timestamp = ts;
        return e;
    }
    // Kernel AK8963 ioctl ABI. Single measurements are started one poll
    // ahead so the conversion runs concurrently with the MPU.
    int mode(uint8_t value) {
        return ioctl(ch[MAG].fd, _IOW(0xa1, 0x10, char), &value) < 0 ? -errno : 0;
    }
    int compass(bool on) {
        auto& c = ch[MAG];
        measuring = false;
        if (!on) return mode(0);
        if (c.fd < 0) c.fd = open("/dev/akm8963_dev", O_RDWR | O_CLOEXEC);
        if (c.fd < 0) return -errno;
        uint8_t asa[3];
        if (ioctl(c.fd, _IOR(0xa1, 0x21, unsigned char[3]), asa) < 0) return -errno;
        for (int i = 0; i < 3; ++i) gain[i] = .15f * (128 + asa[i]) / 256;
        return mode(0);
    }
    void magnetic(int64_t ts) {
        auto& c = ch[MAG];
        if (!measuring) {
            measuring = mode(0x11) == 0;
            c.due = ts + (measuring ? 12 : 100) * ms;
            return;
        }
        measuring = false;
        uint8_t buf[8];
        if (ioctl(c.fd, _IOR(0xa1, 0x22, unsigned char[8]), buf) < 0 || !(buf[0] & 1) ||
            (buf[7] & 8)) {
            mode(0);
            c.due = now() + 100 * ms;
            return;
        }
        float v[3];
        for (int i = 0; i < 3; ++i) v[i] = int16_t(buf[2 * i + 1] | buf[2 * i + 2] << 8) * gain[i];
        auto& e = event(MAG, ts);
        // MPU_COMPASS_ORIENTATION in board-pisces.h, after the factory
        // sensitivity adjustment. Raw ioctl samples bypass akmd.
        e.magnetic.x = -v[0];
        e.magnetic.y = -v[1];
        e.magnetic.z = v[2];
        bool calibrated = magnet.apply(e.data);
        float field = std::hypot(e.data[0], e.data[1], e.data[2]);
        e.magnetic.status = field < 15 || field > 90 ? SENSOR_STATUS_UNRELIABLE
                                                     : calibrated ? SENSOR_STATUS_ACCURACY_MEDIUM
                                                                  : SENSOR_STATUS_ACCURACY_LOW;
        c.due = ts + c.period - 12 * ms;
    }
    static std::string path(int h) {
        return "/sys/devices/virtual/input/input" + std::to_string(h - 2) + "/";
    }
    int input(int h, bool on) {
        auto& c = ch[h];
        const char* names[] = {"bmp180", "lightsensor", "proximity"};
        if (c.fd < 0) {
            std::string file = "/dev/input/event" + std::to_string(h - 2);
            int fd = open(file.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) return -errno;
            char name[64]{};
            if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0 || strcmp(name, names[h - BAR])) {
                close(fd);
                return -ENODEV;
            }
            c.fd = fd;
        }
        if (on && h != PROX) {
            int rc = put(path(h) + "poll_delay", h == BAR ? std::to_string(c.period) : "200000000");
            if (rc) return rc;
        }
        return put(path(h) + "enable", on ? "1" : "0");
    }
    int enable(int h, bool on) {
        auto& c = ch[h];
        if (on == c.active) return 0;
        int rc;
        if (h <= GYR) {
            rc = configure(h == ACC ? on : ch[ACC].active, h == GYR ? on : ch[GYR].active);
            if (rc) configure(ch[ACC].active, ch[GYR].active);
        } else if (h == MAG)
            rc = compass(on);
        else
            rc = input(h, on);
        if (rc) {
            ALOGE("activate %d=%d: %s", h, on, strerror(-rc));
            return rc;
        }
        c.active = on;
        c.previous = -1;
        c.due = h >= BAR ? now() + (h == PROX ? 20 : 100) * ms : 0;
        notify();
        return 0;
    }
    void motion(int64_t ts) {
        int16_t sample[12];
        int len = ch[ACC].active && ch[GYR].active ? 24 : 16;
        if (read(ch[ACC].fd, sample, len) != len) return;
        int offset = 0;
        for (int h : {GYR, ACC}) {
            auto& c = ch[h];
            if (!c.active) continue;
            if (ts + 2 * ms >= c.due) {
                auto& e = event(h, ts);
                for (int i = 0; i < 3; ++i)
                    e.data[i] = sample[offset + i] * (h == GYR ? gyroScale : accelScale);
                e.acceleration.status = SENSOR_STATUS_ACCURACY_MEDIUM;
                if (h == ACC) {
                    float movement = 0;
                    for (int i = 0; i < 3; i++) {
                        movement += std::abs(e.data[i] - previousAccel[i]);
                        previousAccel[i] = e.data[i];
                    }
                    still = movement < .25f ? std::min(still + 1, 10) : 0;
                    float norm = std::hypot(e.data[0], e.data[1], e.data[2]);
                    gravity.apply(e.data, still >= 4 && norm > 8 && norm < 11.6f);
                }
                c.due = ts + c.period;
            }
            offset += 3;
        }
    }
    void scalar(int h, int64_t ts) {
        auto& c = ch[h];
        // evdev suppresses repeated ABS values. Query the current state at
        // activation and on pressure deadlines even when the value is steady.
        int axis = h == BAR ? ABS_PRESSURE : h == ALS ? ABS_MISC : ABS_DISTANCE;
        input_absinfo info{};
        c.due = ts + (h == BAR ? c.period : 200 * ms);
        if (ioctl(c.fd, EVIOCGABS(axis), &info) < 0) return;
        if (h == BAR) {
            if (info.value >= 30000 && info.value <= 110000)
                event(h, ts).pressure = info.value * .01f;
        } else {
            c.due = INT64_MAX;
            if (c.previous == info.value) return;
            c.previous = info.value;
            event(h, ts).data[0] = info.value * (h == ALS ? .001f : 5.f);
        }
    }
};

int activate(sensors_poll_device_t* api, int h, int on) {
    if (h < ACC || h >= END) return -EINVAL;
    auto* d = reinterpret_cast<Device*>(api);
    std::lock_guard<std::mutex> guard(d->lock);
    return d->enable(h, on);
}
int delay(sensors_poll_device_t* api, int h, int64_t ns) {
    if (h < ACC || h >= END || ns < 0) return -EINVAL;
    auto* d = reinterpret_cast<Device*>(api);
    std::lock_guard<std::mutex> guard(d->lock);
    auto& c = d->ch[h];
    c.period = std::clamp(ns, (h == BAR ? 100 : 20) * ms, 200 * ms);
    if (c.active && h == BAR) return put(Device::path(h) + "poll_delay", std::to_string(c.period));
    return 0;
}
int pollEvents(sensors_poll_device_t* api, sensors_event_t* events, int count) {
    if (count < 1) return -EINVAL;
    auto* d = reinterpret_cast<Device*>(api);
    std::unique_lock<std::mutex> guard(d->lock);
    while (d->queue.empty()) {
        pollfd fds[END]{};
        for (auto& f : fds) {
            f.fd = -1;
            f.events = POLLIN;
        }
        fds[0].fd = d->wake;
        auto& ch = d->ch;
        if (ch[ACC].active || ch[GYR].active) fds[ACC].fd = ch[ACC].fd;
        int64_t next = INT64_MAX;
        for (int h = MAG; h < END; ++h) {
            if (!ch[h].active) continue;
            next = std::min(next, ch[h].due);
            if (h >= BAR) fds[h].fd = ch[h].fd;
        }
        int timeout = next == INT64_MAX ? -1 : std::max<int64_t>(0, (next - now() + ms - 1) / ms);
        guard.unlock();
        int rc = TEMP_FAILURE_RETRY(poll(fds, END, timeout));
        if (rc < 0) return -errno;
        guard.lock();
        if (fds[0].revents) {
            eventfd_t v;
            eventfd_read(d->wake, &v);
            continue;
        }
        int64_t ts = now();
        if (fds[ACC].revents & POLLIN) d->motion(ts);
        if (ch[MAG].active && ts >= ch[MAG].due) d->magnetic(ts);
        for (int h = BAR; h < END; ++h) {
            if (!ch[h].active) continue;
            if (fds[h].revents & POLLIN) {
                input_event ev[32];
                while (read(fds[h].fd, ev, sizeof(ev)) > 0) {
                }
                if (h != BAR) ch[h].due = ts;
            }
            if (ts >= ch[h].due) d->scalar(h, ts);
        }
    }
    int n = 0;
    while (n < count && !d->queue.empty()) {
        events[n++] = d->queue.front();
        d->queue.pop_front();
    }
    return n;
}
int openDevice(const hw_module_t* module, const char*, hw_device_t** out) {
    auto* d = new Device;
    d->ch[ACC].fd = open("/dev/iio:device1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (d->ch[ACC].fd < 0 || d->wake < 0) {
        delete d;
        return -ENODEV;
    }
    configure(false, false);
    d->ch[BAR].period = 100 * ms;
    d->api.common.tag = HARDWARE_DEVICE_TAG;
    d->api.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    d->api.common.module = const_cast<hw_module_t*>(module);
    d->api.common.close = [](hw_device_t* dev) {
        auto* d = reinterpret_cast<Device*>(dev);
        for (int h = ACC; h < END; ++h) d->enable(h, false);
        delete d;
        return 0;
    };
    d->api.activate = activate;
    d->api.setDelay = delay;
    d->api.poll = pollEvents;
    d->api.batch = [](sensors_poll_device_1_t* api, int h, int flags, int64_t ns, int64_t) {
        if (flags & SENSORS_BATCH_DRY_RUN) return h >= ACC && h < END ? 0 : -EINVAL;
        return delay(&api->v0, h, ns);
    };
    d->api.flush = [](sensors_poll_device_1_t* api, int h) {
        auto* d = reinterpret_cast<Device*>(api);
        std::lock_guard<std::mutex> guard(d->lock);
        if (h < ACC || h >= END || !d->ch[h].active) return -EINVAL;
        d->queue.emplace_back();
        auto& e = d->queue.back();
        e.version = META_DATA_VERSION;
        e.type = SENSOR_TYPE_META_DATA;
        e.meta_data.what = META_DATA_FLUSH_COMPLETE;
        e.meta_data.sensor = h;
        d->notify();
        return 0;
    };
    *out = &d->api.common;
    return 0;
}
hw_module_methods_t methods = {.open = openDevice};
}  // namespace
sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {.tag = HARDWARE_MODULE_TAG,
               .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
               .hal_api_version = HARDWARE_HAL_API_VERSION,
               .id = SENSORS_HARDWARE_MODULE_ID,
               .name = "Pisces sensors",
               .author = "LineageOS",
               .methods = &methods},
    .get_sensors_list =
        [](sensors_module_t*, const sensor_t** list) {
            *list = sensors;
            return END - 1;
        },
};
