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
#include <grp.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <chrono>
#include <algorithm>
#include "yuv_convert.h"
#include "exposure_parse.h"

volatile sig_atomic_t stop = 0;
void sighandler(int) { stop = 1; }

// Runtime exposure control: write a number in [-2, 2] to this file and the
// next frame-loop check (about once a second) passes it to
// setColorAutoExposure. Negative darkens (e.g. phone screens for QR codes).
// The file is root:<group> 0660; the group comes from KINECT_EXPOSURE_GROUP
// (default "video"), so add whoever needs to adjust exposure to it.
static const char* kControlDir = "/run/kinect-webcam";
static const char* kExposureFile = "/run/kinect-webcam/exposure";

// Ensure kControlDir is a real directory, owned by root and not writable by
// group/other (creating it 0755 if missing). Logs one line and returns false
// if it can't be made safe.
static bool ensureControlDir() {
    struct stat st;
    if (lstat(kControlDir, &st) < 0) {
        if (errno != ENOENT) {
            std::cerr << "Exposure control disabled: lstat " << kControlDir << ": " << strerror(errno) << std::endl;
            return false;
        }
        if (mkdir(kControlDir, 0755) < 0 && errno != EEXIST) {
            std::cerr << "Exposure control disabled: mkdir " << kControlDir << ": " << strerror(errno) << std::endl;
            return false;
        }
        if (lstat(kControlDir, &st) < 0) {
            std::cerr << "Exposure control disabled: lstat " << kControlDir << ": " << strerror(errno) << std::endl;
            return false;
        }
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))) {
        std::cerr << "Exposure control disabled: " << kControlDir
                  << " is not a root-owned directory without group/other write" << std::endl;
        return false;
    }
    // umask may have stripped bits from a freshly made directory; others need to traverse it.
    if ((st.st_mode & 07777) != 0755 && chmod(kControlDir, 0755) < 0) {
        std::cerr << "Exposure control disabled: chmod " << kControlDir << ": " << strerror(errno) << std::endl;
        return false;
    }
    return true;
}

// A safe control file is a regular file owned by root with a single link.
static bool safeExposureFile(const struct stat& st) {
    return S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink == 1;
}

// (Re)create the exposure file as root:<gid> 0660 holding `value`.
// Returns false (with errno set where possible) on any failure.
static bool createExposureFile(float value, gid_t gid) {
    if (unlink(kExposureFile) < 0 && errno != ENOENT) return false;
    int efd = open(kExposureFile, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (efd < 0) return false;
    struct stat st;
    bool ok = fstat(efd, &st) == 0 && safeExposureFile(st) &&
              fchown(efd, 0, gid) == 0 && fchmod(efd, 0660) == 0;
    if (ok) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "%g\n", value);
        ok = write(efd, buf, n) == n;
    }
    int saved = errno;
    close(efd);
    errno = saved;
    return ok;
}

// Read and parse the exposure file. Returns false if unsafe, unreadable or invalid.
static bool readExposureFile(float& out) {
    int efd = open(kExposureFile, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (efd < 0) return false;
    struct stat st;
    if (fstat(efd, &st) < 0 || !safeExposureFile(st)) {
        close(efd);
        return false;
    }
    char buf[64];
    ssize_t n = read(efd, buf, sizeof(buf) - 1);
    close(efd);
    if (n <= 0) return false;
    buf[n] = '\0';
    return parseExposureValue(buf, out);
}

static bool sameFileState(const struct stat& a, const struct stat& b) {
    return a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec &&
           a.st_size == b.st_size && a.st_ino == b.st_ino;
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
    signal(SIGTERM, sighandler);  // systemd stops the service with SIGTERM

    // Exposure control file (see kExposureFile). Failure here is non-fatal.
    float current_exposure = 0.0f;
    bool exposure_ctl = false;
    gid_t exposure_gid = 0;
    struct stat exposure_st;
    memset(&exposure_st, 0, sizeof(exposure_st));
    {
        const char* group = getenv("KINECT_EXPOSURE_GROUP");
        if (!group || !*group) group = "video";
        struct group* gr = getgrnam(group);
        if (!gr) {
            std::cerr << "Exposure control disabled: unknown group " << group << std::endl;
        } else if (ensureControlDir()) {
            exposure_gid = gr->gr_gid;
            if (!createExposureFile(0.0f, exposure_gid) || lstat(kExposureFile, &exposure_st) < 0) {
                std::cerr << "Exposure control disabled: cannot create " << kExposureFile
                          << ": " << strerror(errno) << std::endl;
            } else {
                exposure_ctl = true;
                std::cout << "Exposure control: echo <-2..2> > " << kExposureFile
                          << " (group " << group << ")" << std::endl;
            }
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
            if (lstat(kExposureFile, &st) < 0) {
                if (errno == ENOENT) {
                    // Deleted: recreate it holding the value currently in effect.
                    if (!ensureControlDir()) {
                        exposure_ctl = false;
                    } else if (createExposureFile(current_exposure, exposure_gid) &&
                               lstat(kExposureFile, &st) == 0) {
                        exposure_st = st;
                        std::cout << "Exposure file was missing, recreated" << std::endl;
                    }
                }
            } else if (!sameFileState(st, exposure_st)) {
                exposure_st = st;
                float value;
                if (readExposureFile(value)) {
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