#include <libfreenect2/libfreenect2.hpp>
#include <libfreenect2/frame_listener_impl.h>
#include <libfreenect2/registration.h>
#include <libfreenect2/packet_pipeline.h>
#include <iostream>
#include <signal.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/stat.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <chrono>
#include <algorithm>
#include "yuv_convert.h"

bool stop = false;
void sighandler(int) { stop = true; }

// Runtime exposure control: write a float in [-2, 2] to this file and the
// next frame-loop check (about once a second) passes it to
// setColorAutoExposure. Negative darkens (e.g. phone screens for QR codes).
static const char* kControlDir = "/run/kinect-webcam";
static const char* kExposureFile = "/run/kinect-webcam/exposure";

// Write `value` to the exposure file (creating it, mode 0666). Returns false on error.
static bool writeExposureFile(float value) {
    int efd = open(kExposureFile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (efd < 0) return false;
    fchmod(efd, 0666);  // umask would otherwise strip group/other write
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%g\n", value);
    bool ok = write(efd, buf, n) == n;
    close(efd);
    return ok;
}

// Parse a float from the exposure file. Returns false if unreadable/invalid.
static bool readExposureFile(float& out) {
    int efd = open(kExposureFile, O_RDONLY);
    if (efd < 0) return false;
    char buf[64];
    ssize_t n = read(efd, buf, sizeof(buf) - 1);
    close(efd);
    if (n <= 0) return false;
    buf[n] = '\0';
    char* end = nullptr;
    errno = 0;
    float v = strtof(buf, &end);
    if (end == buf || errno != 0 || !std::isfinite(v)) return false;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return false;
    out = v;
    return true;
}

static bool sameMtime(const struct stat& a, const struct stat& b) {
    return a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

int main(int argc, char *argv[]) {
    std::string device_path = "/dev/video2";
    if (argc > 1) device_path = argv[1];

    // Open V4L2 device
    int fd = open(device_path.c_str(), O_RDWR);
    if (fd < 0) {
        std::cerr << "Failed to open " << device_path << std::endl;
        return 1;
    }

    // Set format
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = 1920;
    fmt.fmt.pix.height = 1080;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    fmt.fmt.pix.sizeimage = 1920 * 1080 * 3 / 2;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    // Declare what we actually write: limited-range BT.601 (see yuv_convert.h)
    fmt.fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
    fmt.fmt.pix.ycbcr_enc = V4L2_YCBCR_ENC_601;
    fmt.fmt.pix.quantization = V4L2_QUANTIZATION_LIM_RANGE;

    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        std::cerr << "Failed to set format" << std::endl;
        close(fd);
        return 1;
    }

    // Initialize Kinect
    libfreenect2::Freenect2 freenect2;
    libfreenect2::Freenect2Device *dev = nullptr;
    libfreenect2::PacketPipeline *pipeline = nullptr;

    if (freenect2.enumerateDevices() == 0) {
        std::cerr << "No Kinect device found!" << std::endl;
        close(fd);
        return 1;
    }

    std::string serial = freenect2.getDefaultDeviceSerialNumber();
    
    // Try different pipelines for better performance
    pipeline = new libfreenect2::CpuPacketPipeline();
    
    dev = freenect2.openDevice(serial, pipeline);
    if (!dev) {
        std::cerr << "Failed to open Kinect device!" << std::endl;
        close(fd);
        return 1;
    }

    // Setup listener for color only
    libfreenect2::SyncMultiFrameListener listener(libfreenect2::Frame::Color);
    libfreenect2::FrameMap frames;
    dev->setColorFrameListener(&listener);

    // Start device
    if (!dev->startStreams(true, false)) {  // RGB only, no depth
        std::cerr << "Failed to start streams!" << std::endl;
        dev->close();
        close(fd);
        return 1;
    }

    std::cout << "Kinect started, streaming to " << device_path << std::endl;
    std::cout << "No window needed - direct streaming!" << std::endl;
    std::cout << "Press Ctrl+C to stop" << std::endl;

    signal(SIGINT, sighandler);

    // Exposure control file (see kExposureFile). Failure here is non-fatal.
    float current_exposure = 0.0f;
    bool exposure_ctl = true;
    struct stat exposure_st;
    memset(&exposure_st, 0, sizeof(exposure_st));
    if (mkdir(kControlDir, 0755) < 0 && errno != EEXIST) {
        std::cerr << "Exposure control disabled: cannot create " << kControlDir
                  << ": " << strerror(errno) << std::endl;
        exposure_ctl = false;
    } else {
        chmod(kControlDir, 0755);
        if (!writeExposureFile(0.0f) || stat(kExposureFile, &exposure_st) < 0) {
            std::cerr << "Exposure control disabled: cannot write " << kExposureFile
                      << ": " << strerror(errno) << std::endl;
            exposure_ctl = false;
        } else {
            std::cout << "Exposure control: echo <-2..2> > " << kExposureFile << std::endl;
        }
    }
    bool exposure_invalid_logged = false;
    auto next_exposure_check = std::chrono::steady_clock::now() + std::chrono::seconds(1);

    // Allocate YUV buffer
    size_t yuv_size = 1920 * 1080 * 3 / 2;
    uint8_t *yuv_buffer = new uint8_t[yuv_size];

    while (!stop) {
        if (!listener.waitForNewFrame(frames, 10 * 1000)) {
            std::cerr << "Timeout waiting for frames" << std::endl;
            continue;
        }

        libfreenect2::Frame *rgb = frames[libfreenect2::Frame::Color];
        
        // Convert BGRX to YUV420
        convertBGRXtoYUV420((uint8_t*)rgb->data, yuv_buffer, 1920, 1080);
        
        // Write to V4L2 device
        if (write(fd, yuv_buffer, yuv_size) < 0) {
            std::cerr << "Failed to write to device" << std::endl;
        }
        
        listener.release(frames);

        // About once a second: apply a changed exposure file.
        if (exposure_ctl && std::chrono::steady_clock::now() >= next_exposure_check) {
            next_exposure_check = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            struct stat st;
            if (stat(kExposureFile, &st) < 0) {
                // Deleted: recreate it holding the value currently in effect.
                mkdir(kControlDir, 0755);
                if (writeExposureFile(current_exposure) && stat(kExposureFile, &st) == 0) {
                    exposure_st = st;
                    std::cout << "Exposure file was missing, recreated" << std::endl;
                }
            } else if (!sameMtime(st, exposure_st)) {
                exposure_st = st;
                float value;
                if (readExposureFile(value)) {
                    value = std::min(2.0f, std::max(-2.0f, value));
                    dev->setColorAutoExposure(value);
                    current_exposure = value;
                    exposure_invalid_logged = false;
                    std::cout << "Exposure compensation set to " << value << std::endl;
                } else if (!exposure_invalid_logged) {
                    std::cerr << "Ignoring invalid content in " << kExposureFile << std::endl;
                    exposure_invalid_logged = true;
                }
            }
        }
    }

    delete[] yuv_buffer;
    dev->stop();
    dev->close();
    close(fd);
    delete pipeline;

    return 0;
}