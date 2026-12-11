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
#include <vector>
#include <poll.h>
#include "yuv_convert.h"
#include "exposure_parse.h"

// IR frames are 512x424 floats in [0, 65535]. sqrt() maps that onto 0..256
// and lifts the dark range, which gives a usable greyscale image (Howdy).
static void convertIRtoYUV420(const float* ir, uint8_t* yuv, int width, int height) {
    uint8_t* y = yuv;
    for (int i = 0; i < width * height; i++) {
        float v = ir[i] > 0.0f ? std::sqrt(ir[i]) : 0.0f;
        if (v > 255.0f) v = 255.0f;
        y[i] = (uint8_t)(16 + (int)(v * 219.0f / 255.0f));
    }
    memset(yuv + width * height, 128, width * height / 2);  // neutral chroma
}

static int openLoopback(const std::string& path, int w, int h) {
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
        std::cerr << "Failed to open " << path << std::endl;
        return -1;
    }
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = w;
    fmt.fmt.pix.height = h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
    fmt.fmt.pix.sizeimage = w * h * 3 / 2;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    // Declare what we actually write: limited-range BT.601 (see yuv_convert.h)
    fmt.fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
    fmt.fmt.pix.ycbcr_enc = V4L2_YCBCR_ENC_601;
    fmt.fmt.pix.quantization = V4L2_QUANTIZATION_LIM_RANGE;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        std::cerr << "Failed to set format on " << path << std::endl;
        close(fd);
        return -1;
    }
    return fd;
}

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

// v4l2loopback (>= 0.13) queues this private event on STREAMON/STREAMOFF of a
// capture client; count is 1 while at least one reader is streaming.
#define V4L2_EVENT_PRI_CLIENT_USAGE (V4L2_EVENT_PRIVATE_START + 0x08E00000 + 1)
struct v4l2_event_client_usage { __u32 count; };

static bool subscribeUsage(int fd) {
    struct v4l2_event_subscription sub;
    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_PRI_CLIENT_USAGE;
    // Also queue the current count now, in case a reader is already
    // streaming (e.g. after a service restart).
    sub.flags = V4L2_EVENT_SUB_FL_SEND_INITIAL;
    return ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) == 0;
}

// Drain pending usage events on fd; update `active` with the latest count.
// Only call after poll() reported POLLPRI: the fd is blocking, so DQEVENT on
// an empty queue would wait. ev.pending says how many are still queued.
static void drainUsage(int fd, bool& active) {
    struct v4l2_event ev;
    do {
        memset(&ev, 0, sizeof(ev));
        if (ioctl(fd, VIDIOC_DQEVENT, &ev) < 0) return;
        if (ev.type == V4L2_EVENT_PRI_CLIENT_USAGE)
            active = ((struct v4l2_event_client_usage*)&ev.u)->count > 0;
    } while (ev.pending > 0);
}

static void writeBlack(int fd, int w, int h) {
    std::vector<uint8_t> buf(w * h * 3 / 2);
    memset(buf.data(), 16, w * h);
    memset(buf.data() + w * h, 128, w * h / 2);
    if (write(fd, buf.data(), buf.size()) < 0)
        std::cerr << "Failed to write placeholder frame" << std::endl;
}

int main(int argc, char *argv[]) {
    // Usage: kinect2v4l2 [color_device] [ir_device]
    // The Kinect only streams while a reader is streaming from one of the
    // devices (on-demand); KINECT_IDLE_GRACE seconds after the last reader
    // leaves it stops again. Set KINECT_ALWAYS_ON=1 to stream continuously.
    std::string device_path = argc > 1 ? argv[1] : "/dev/video2";
    std::string ir_path = argc > 2 ? argv[2] : "";
    const bool always_on = getenv("KINECT_ALWAYS_ON") && atoi(getenv("KINECT_ALWAYS_ON")) == 1;
    int grace_s = getenv("KINECT_IDLE_GRACE") ? atoi(getenv("KINECT_IDLE_GRACE")) : 5;
    if (grace_s < 0) grace_s = 0;

    int fd = openLoopback(device_path, 1920, 1080);
    if (fd < 0) return 1;
    int ir_fd = -1;
    if (!ir_path.empty()) {
        ir_fd = openLoopback(ir_path, 512, 424);
        if (ir_fd < 0) { close(fd); return 1; }
    }
    // A first frame makes the devices show up as capture devices
    // (exclusive_caps=1) so readers can open them while the Kinect is off.
    writeBlack(fd, 1920, 1080);
    if (ir_fd >= 0) writeBlack(ir_fd, 512, 424);

    bool on_demand = !always_on;
    if (on_demand && (!subscribeUsage(fd) || (ir_fd >= 0 && !subscribeUsage(ir_fd)))) {
        std::cerr << "v4l2loopback client-usage events unavailable, streaming continuously" << std::endl;
        on_demand = false;
    }

    libfreenect2::Freenect2 freenect2;
    if (freenect2.enumerateDevices() == 0) {
        std::cerr << "No Kinect device found!" << std::endl;
        return 1;
    }
    std::string serial = freenect2.getDefaultDeviceSerialNumber();
    // IR needs the depth pipeline: run it on the GPU via OpenCL when
    // libfreenect2 was built with it, otherwise fall back to the CPU.
    libfreenect2::PacketPipeline *pipeline = nullptr;
#ifdef LIBFREENECT2_WITH_OPENCL_SUPPORT
    if (ir_fd >= 0) pipeline = new libfreenect2::OpenCLPacketPipeline();
#endif
    if (!pipeline) pipeline = new libfreenect2::CpuPacketPipeline();
    libfreenect2::Freenect2Device *dev = freenect2.openDevice(serial, pipeline);
    if (!dev) {
        std::cerr << "Failed to open Kinect device!" << std::endl;
        return 1;
    }

    libfreenect2::SyncMultiFrameListener color_listener(libfreenect2::Frame::Color);
    libfreenect2::SyncMultiFrameListener ir_listener(libfreenect2::Frame::Ir | libfreenect2::Frame::Depth);
    dev->setColorFrameListener(&color_listener);
    if (ir_fd >= 0) dev->setIrAndDepthFrameListener(&ir_listener);
    libfreenect2::FrameMap frames;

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

    std::vector<uint8_t> yuv(1920 * 1080 * 3 / 2), ir_yuv(512 * 424 * 3 / 2);

    bool want_color = !on_demand, want_ir = !on_demand && ir_fd >= 0;
    bool run_color = false, run_ir = false;   // what the Kinect is streaming
    auto color_last_used = std::chrono::steady_clock::now();
    auto ir_last_used = color_last_used;

    std::cout << "Kinect ready on " << device_path << (ir_fd >= 0 ? " + " + ir_path : "")
              << (on_demand ? " (on demand)" : " (always on)") << std::endl;

    while (!stop) {
        bool streaming = run_color || run_ir;
        if (on_demand) {
            struct pollfd pfds[2] = {{fd, POLLPRI, 0}, {ir_fd, POLLPRI, 0}};
            int n = poll(pfds, ir_fd >= 0 ? 2 : 1, streaming ? 0 : 500);
            if (n > 0) {
                if (pfds[0].revents & POLLPRI) drainUsage(fd, want_color);
                if (ir_fd >= 0 && (pfds[1].revents & POLLPRI)) drainUsage(ir_fd, want_ir);
            }
        }

        // Decide what should be streaming. Keep each stream up for grace_s after
        // its last reader leaves, so back-to-back uses (e.g. Howdy retries) are
        // instant. Each stream has its own timer, so one can't keep the other up.
        auto now = std::chrono::steady_clock::now();
        if (want_color) color_last_used = now;
        if (want_ir) ir_last_used = now;
        const auto grace = std::chrono::seconds(grace_s);
        bool need_color = want_color || (run_color && now - color_last_used < grace);
        bool need_ir = want_ir || (run_ir && now - ir_last_used < grace);
        if (need_color != run_color || need_ir != run_ir) {
            if (streaming) dev->stop();
            if (need_color || need_ir) {
                if (!dev->startStreams(need_color, need_ir)) {
                    std::cerr << "Failed to start streams!" << std::endl;
                    break;
                }
                if (need_color && current_exposure != 0.0f) dev->setColorAutoExposure(current_exposure);
            }
            run_color = need_color;
            run_ir = need_ir;
            std::cout << "Streaming: color " << (run_color ? "on" : "off")
                      << ", IR " << (run_ir ? "on" : "off") << std::endl;
            streaming = run_color || run_ir;
        }
        if (!streaming) continue;

        bool got = false;
        if (run_color && color_listener.hasNewFrame()) {
            color_listener.waitForNewFrame(frames);
            convertBGRXtoYUV420((uint8_t*)frames[libfreenect2::Frame::Color]->data, yuv.data(), 1920, 1080);
            if (write(fd, yuv.data(), yuv.size()) < 0) std::cerr << "Failed to write to device" << std::endl;
            color_listener.release(frames);
            got = true;
        }
        if (run_ir && ir_listener.hasNewFrame()) {
            ir_listener.waitForNewFrame(frames);
            convertIRtoYUV420((const float*)frames[libfreenect2::Frame::Ir]->data, ir_yuv.data(), 512, 424);
            if (write(ir_fd, ir_yuv.data(), ir_yuv.size()) < 0) std::cerr << "Failed to write to IR device" << std::endl;
            ir_listener.release(frames);
            got = true;
        }
        if (!got) usleep(2000);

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
                    if (run_color) dev->setColorAutoExposure(value);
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

    if (run_color || run_ir) dev->stop();
    dev->close();
    close(fd);
    if (ir_fd >= 0) close(ir_fd);
    // No `delete pipeline`: openDevice() took ownership and frees it.
    return 0;
}
