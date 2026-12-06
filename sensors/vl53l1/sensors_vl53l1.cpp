// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 The LineageOS Project

// Legacy sensors HAL module for the VL53L1 time-of-flight sensor, driving /dev/stmvl53l1_ranging

#define LOG_TAG "TOFSensor"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <hardware/hardware.h>
#include <hardware/sensors.h>
#include <log/log.h>

namespace {

constexpr const char* kDevicePath = "/dev/stmvl53l1_ranging";
constexpr const char* kCalibrationPath = "/mnt/vendor/persist/camera/vl53l1_cali.bin";

// Driver ioctls, _IO('p', n) with the payload sizes of the kernel's stmvl53l1_if.h
constexpr unsigned long kIoctlStart = _IO('p', 0x01);
constexpr unsigned long kIoctlStop = _IO('p', 0x05);
constexpr unsigned long kIoctlMzDataBlocking = _IOC(_IOC_READ, 'p', 0x11, 0x80);
constexpr unsigned long kIoctlApplyCalibration = _IOC(_IOC_READ | _IOC_WRITE, 'p', 0x15, 0x19c);

// The calibration file holds the VL53L1_CalibrationData_t part of the ioctl payload
constexpr size_t kCalibrationFileSize = 0x198;
constexpr size_t kCalibrationIoctlSize = 0x19c;
constexpr uint32_t kCalibrationMagic = 0xecab;

// Layout of VL53L1_MultiRangingData_t as returned by kIoctlMzDataBlocking
struct TargetRange {
    uint8_t rangeQualityLevel;
    int16_t rangeMaxMilliMeter;
    int16_t rangeMinMilliMeter;
    uint32_t signalRateRtnMegaCps;  // 16.16 fixed point
    uint32_t ambientRateRtnMegaCps;
    uint32_t sigmaMilliMeter;
    int16_t rangeMilliMeter;
    uint8_t rangeFractionalPart;
    uint8_t rangeStatus;
    uint8_t extendedRange;
};

struct MultiRangingData {
    uint32_t timeStamp;  // milliseconds since the stream start
    uint8_t streamCount;
    uint8_t roiNumber;
    uint8_t numberOfObjectsFound;
    uint8_t roiStatus;
    TargetRange rangeData[4];
    uint8_t hasXtalkValueChanged;
    uint16_t effectiveSpadRtnCount;
    int16_t dmaxMilliMeter;
    uint8_t recommendedDistanceMode;
};

static_assert(sizeof(TargetRange) == 28, "unexpected VL53L1_TargetRangeData_t size");
static_assert(sizeof(MultiRangingData) == 0x80, "unexpected VL53L1_MultiRangingData_t size");

// Range status values of the VL53L1 API
constexpr uint8_t kStatusRangeValid = 0;
constexpr uint8_t kStatusWrapTargetFail = 6;
constexpr uint8_t kStatusMergedPulse = 11;
constexpr uint8_t kStatusLackOfSignal = 12;
constexpr uint8_t kStatusNone = 255;

// Reported distance when nothing is in range
constexpr int kRangeNone = 0x1fff;

// Confidence levels reported to clients
constexpr int kConfidenceNone = 0;
constexpr int kConfidenceValid = 1;
constexpr int kConfidenceOutOfRange = 2;

constexpr int kHistory = 5;

int tof_dev_fd = -1;
int64_t tof_open_time;

// Filter state kept across polls
int distanceQ[kHistory];
int distanceQIndex;
int confidences[kHistory];
int confidenceIndex;
int curRange = -1;
int curNearLimit = -1;
int curFarLimit = -1;
int curConfidence;

int64_t getCurrentTime() {
    timespec ts = {};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int readFile(const char* path, void* buf, size_t len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        ALOGE("Unable to open %s for read", path);
        return -1;
    }

    char* p = static_cast<char*>(buf);
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            ALOGE("Unable to read all data from %s", path);
            close(fd);
            return -1;
        }
        len -= n;
        p += n;
    }

    close(fd);
    return 0;
}

int applyCalibrationFromFile(const char* path) {
    alignas(8) uint8_t data[kCalibrationIoctlSize + 4] = {};
    uint32_t head;

    int ret = readFile(path, data, kCalibrationFileSize);
    memcpy(&head, data, sizeof(head));

    if (ret == -1) {
        // A partial read of a file in the old layout is still passed on
        if ((head >> 16) != kCalibrationMagic) {
            ALOGE("%s,version=0x%x", path, head);
            return -1;
        }
        ALOGE("Read old calibration structure 0x%x\nContinue and pass it to the driver\n", head);
    }
    ALOGE("%s,version=0x%x", path, head);

    ret = ioctl(tof_dev_fd, kIoctlApplyCalibration, data);
    if (ret != 0) {
        ALOGE("%d %s", ret, strerror(errno));
    }
    return ret;
}

int stopTofSensor() {
    int ret = -1;

    if (tof_dev_fd >= 0) {
        ret = ioctl(tof_dev_fd, kIoctlStop, 0);
        if (ret != 0) {
            if (errno == EBUSY) {
                ALOGE("tof already stopped.");
            } else {
                ALOGE("tof stop error:%d %s", ret, strerror(errno));
            }
        }
    }

    tof_open_time = 0;
    return ret;
}

int openTofSensor() {
    tof_open_time = 0;
    if (tof_dev_fd >= 0) {
        return 0;
    }

    int ret = 0;
    tof_dev_fd = open(kDevicePath, O_RDWR);
    if (tof_dev_fd < 0) {
        ALOGE("open tof device failed");
        ret = -1;
    } else {
        ALOGE("open tof node successfull! tof_dev_fd=%d", tof_dev_fd);
    }
    stopTofSensor();
    return ret;
}

int startTofSensor() {
    if (tof_dev_fd < 0) {
        ALOGE("open tof device failed");
        return -1;
    }

    ALOGE("tof apply cali data beging@!");
    int cal = applyCalibrationFromFile(kCalibrationPath);
    if (cal < 0) {
        ALOGE("tof apply cali data fail@!");
    } else {
        ALOGE("tof apply cali data successfull@!");
    }

    int ret = ioctl(tof_dev_fd, kIoctlStart, 0);
    tof_open_time = getCurrentTime();

    if (ret == 0) {
        ALOGE("start tof.");
    } else if (errno == EBUSY) {
        ALOGE("tof already started or calibrating");
    } else {
        ALOGE("start tof error: %d, %s", ret, strerror(errno));
    }
    return ret;
}

int closeTofSensor() {
    if (tof_dev_fd >= 0) {
        close(tof_dev_fd);
        tof_dev_fd = -1;
    }
    ALOGE("closeTofSensor");
    return 0;
}

// Replaces a close range by the average of the four lowest of the last five samples
// once all of them are valid
int smoothRange(int range) {
    int idx = distanceQIndex % kHistory;
    distanceQIndex = idx + 1;
    distanceQ[idx] = range;

    int sum = 0;
    int max = 0;
    for (int i = 0; i < kHistory; i++) {
        if (distanceQ[i] < 1) {
            return range;
        }
        sum += distanceQ[i];
        if (distanceQ[i] > max) {
            max = distanceQ[i];
        }
    }

    int diff = sum - max;
    return (diff + 3 >= 7 || diff + 3 < 0) ? diff / 4 : range;
}

// Target picked out of the objects of a measurement, carried over between the events of one poll
struct Measurement {
    int confidence = kConfidenceNone;
    int range = -1;
    int near = -1;
    int far = -1;
    int signal = 0;
};

void evaluateObjects(const MultiRangingData& data, int count, Measurement& m) {
    for (int i = 0; i < count; i++) {
        const TargetRange& t = data.rangeData[i];
        int status = t.rangeStatus;
        int signal = t.signalRateRtnMegaCps >> 16;

        enum { kFinal, kMerged, kDefault } kind;
        if (status == kStatusWrapTargetFail || status == kStatusLackOfSignal) {
            kind = kFinal;
        } else if (status == kStatusRangeValid || status == kStatusMergedPulse ||
                   status == kStatusNone) {
            kind = kMerged;
        } else {
            kind = kDefault;
        }

        if (kind == kFinal) {
            // Target present but without enough signal
            if (m.confidence == kConfidenceValid) continue;
            m.confidence = kConfidenceOutOfRange;
            m.far = -1;
            m.range = t.rangeMinMilliMeter;
            m.near = m.range;
            m.signal = signal;
            continue;
        }

        if (kind == kDefault) {
            if (m.confidence == kConfidenceValid) continue;
            m.confidence = kConfidenceNone;
            m.range = m.near = m.far = -1;
            m.signal = signal;
            continue;
        }

        int range = t.rangeMilliMeter;
        // Too close or too weak targets are ignored unless nothing was seen before
        bool ignore = false;
        if (range < 10) {
            ignore = true;
        } else {
            uint16_t r = static_cast<uint16_t>(range);
            if (r <= 49 && t.signalRateRtnMegaCps < 0x50000) ignore = true;
            else if (r <= 99 && signal <= 2) ignore = true;
        }
        if (ignore) {
            if (m.range == -1) {
                m.confidence = kConfidenceOutOfRange;
                m.far = -1;
                m.range = kRangeNone;
                m.signal = signal;
                m.near = data.dmaxMilliMeter;
            }
            continue;
        }

        if (status == kStatusNone) {
            if (m.confidence == kConfidenceValid) continue;
            m.confidence = kConfidenceOutOfRange;
            m.far = -1;
            m.range = t.rangeMinMilliMeter;
            m.near = data.dmaxMilliMeter;
            m.signal = signal;
            continue;
        }

        // Valid range or merged pulse: keep the nearest valid target
        if (m.range == -1 || m.confidence != kConfidenceValid || m.range > range) {
            m.range = range;
            m.signal = signal;
            m.near = t.rangeMinMilliMeter;
            m.far = t.rangeMaxMilliMeter;
        }
        m.confidence = kConfidenceValid;
        if (status == kStatusMergedPulse) {
            m.range = t.rangeMinMilliMeter;
        }
    }
}

// Reads one measurement and fills count events; returns the number of objects evaluated
int getTofDistance(sensors_event_t* data, int count) {
    if (tof_dev_fd < 0) {
        return -2;
    }

    Measurement m;

    MultiRangingData mz = {};
    int ret = ioctl(tof_dev_fd, kIoctlMzDataBlocking, &mz);
    if (ret != 0) {
        ALOGE("tof_dev_fd:%d tof test distance error: %d %s", tof_dev_fd, ret, strerror(errno));
        return -1;
    }

    int objects = mz.numberOfObjectsFound < 4 ? mz.numberOfObjectsFound : 4;
    if (objects == 0) objects = 1;

    for (int n = 0; n < count; n++) {
        evaluateObjects(mz, objects, m);

        int range = m.range;
        if (range < 100) {
            range = smoothRange(range);
        }
        if (range == kRangeNone) {
            m.confidence = kConfidenceOutOfRange;
        }

        // Publish only once the confidence has been stable for three samples
        if (confidenceIndex <= 4) {
            confidences[confidenceIndex++] = m.confidence;
            curRange = range;
            curFarLimit = m.far;
            curConfidence = m.confidence;
            curNearLimit = m.near;
        } else {
            int idx = confidenceIndex % kHistory;
            confidences[idx] = m.confidence;
            if (confidences[(confidenceIndex - 1) % kHistory] == m.confidence &&
                confidences[(confidenceIndex - 2) % kHistory] == m.confidence) {
                curRange = range;
                curFarLimit = m.far;
                curConfidence = m.confidence;
                curNearLimit = m.near;
            }
            confidenceIndex = (confidenceIndex + 1) % kHistory + kHistory;
        }

        sensors_event_t& ev = data[n];
        ev.timestamp = tof_open_time + static_cast<int64_t>(mz.timeStamp) * 1000000;
        ev.data[0] = static_cast<float>(mz.timeStamp / 1000);
        ev.data[1] = static_cast<float>(mz.timeStamp % 1000);
        ev.data[2] = static_cast<float>(curRange);
        ev.data[3] = static_cast<float>(curConfidence);
        ev.data[4] = static_cast<float>(curNearLimit);
        ev.data[5] = static_cast<float>(curFarLimit);
        ev.data[6] = static_cast<float>(mz.dmaxMilliMeter);
        ev.data[7] = static_cast<float>(m.signal);
    }

    return objects;
}

struct TofDevice {
    sensors_poll_device_t common;
    bool initialized;
};

TofDevice tofDevice;

sensor_t tofSensor = {
    .name = "TOF vl53l1",
    .vendor = "FPS",
    .version = 1,
    .handle = 0,
    .type = 0,
    .maxRange = 3000.0f,
    .resolution = 1.0f,
    .power = 3.0f,
    .minDelay = 1000,
    .fifoReservedEventCount = 0,
    .fifoMaxEventCount = 0,
    .stringType = "sensor.tof",
    .requiredPermission = nullptr,
    .maxDelay = 500000,
    .flags = 0,
    .reserved = {},
};

int tofClose(hw_device_t*) {
    closeTofSensor();
    tofDevice.initialized = false;
    return 0;
}

int tofActivate(sensors_poll_device_t* dev, int handle, int enabled) {
    if (dev == nullptr || tof_dev_fd != handle) {
        return -1;
    }
    return enabled ? startTofSensor() : stopTofSensor();
}

int tofSetDelay(sensors_poll_device_t* dev, int, int64_t ns) {
    if (dev == nullptr) {
        return -1;
    }
    ALOGE("tof setDelay %d", static_cast<int>(ns / 1000000));
    return 0;
}

int tofPoll(sensors_poll_device_t* dev, sensors_event_t* data, int count) {
    if (dev == nullptr) {
        return -1;
    }
    return getTofDistance(data, count);
}

int tofOpen(const hw_module_t* module, const char* name, hw_device_t** device) {
    int ret;

    if (strcmp(name, SENSORS_HARDWARE_POLL) != 0) {
        ret = -EINVAL;
    } else {
        if (tofDevice.initialized) {
            ALOGE("tof map methods 1");
        } else {
            ALOGE("tof map methods 0");
            tofDevice = {};
            tofDevice.common.common.tag = HARDWARE_DEVICE_TAG;
            tofDevice.common.common.version = SENSORS_DEVICE_API_VERSION_1_3;
            tofDevice.common.common.module = const_cast<hw_module_t*>(module);
            tofDevice.common.common.close = tofClose;
            tofDevice.common.activate = tofActivate;
            tofDevice.common.setDelay = tofSetDelay;
            tofDevice.common.poll = tofPoll;
            tof_open_time = 0;

            if (openTofSensor() < 0) {
                return -1;
            }
            tofDevice.initialized = true;
        }
        *device = &tofDevice.common.common;
        ret = 0;
    }

    ALOGE("tof open_sensors X");
    return ret;
}

int tofGetSensorsList(sensors_module_t*, const sensor_t** list) {
    // The sensor is addressed by the file descriptor of the driver node
    if (tof_dev_fd >= 0) {
        tofSensor.handle = tof_dev_fd;
    }
    *list = &tofSensor;
    return 1;
}

hw_module_methods_t tofMethods = {.open = tofOpen};

}  // namespace

extern "C" {

sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
        .hal_api_version = 0,
        .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "TOF SENSORS Module",
        .author = "FPS",
        .methods = &tofMethods,
    },
    .get_sensors_list = tofGetSensorsList,
};

}
