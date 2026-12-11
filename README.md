# OpenKinect v2

Complete Xbox Kinect v2 support for Linux - camera, audio, and everything in between.

## 🎯 What This Project Does

This project provides **complete Linux support** for Xbox Kinect v2, filling the gaps left by existing drivers:

- ✅ **Easy webcam setup** - Works with Zoom, Teams, OBS out-of-the-box
- ✅ **Software beamforming** - Directional audio with the 4-mic array
- ✅ **Audio enhancement** - Noise suppression, gain control, voice focus
- ✅ **Simple installation** - One-command setup with systemd integration
- ✅ **Real-time processing** - Low latency for video calls and streaming

## 🚀 Quick Start

```bash
# Clone and install
git clone https://github.com/BenGWeeks/openkinect-v2.git
cd openkinect-v2
./install.sh

# Start using Kinect as webcam
openkinect-v2 start

# Launch Zoom with Kinect
openkinect-v2 zoom
```

## 📸 Camera Features

- **1080p video** at 30fps
- **Direct V4L2 output** - no CPU-heavy conversions
- **Automatic service** - starts on boot
- **Works everywhere** - Zoom, Teams, Chrome, Firefox, OBS
- **Correct colour range** - writes limited-range BT.601 YU12 (Y 16-235), which is what browsers expect, so bright areas don't clip to white
- **Runtime exposure control** - adjust exposure without restarting the service (see below)
- **Optional IR camera** - a second device with the 512x424 infrared image, e.g. for [Howdy](https://github.com/boltgolt/howdy) face login (see below)
- **On demand** - the Kinect only streams while an app is using one of the cameras (see below)

### IR camera and on-demand streaming

Give `kinect2v4l2` a second device to also publish the infrared stream there, as greyscale YU12 at 512x424:

```bash
kinect2v4l2 /dev/video10 /dev/video11   # colour, IR
```

The IR image needs the depth pipeline, which runs on the GPU through OpenCL when libfreenect2 was built with it (otherwise on the CPU). The infrared image works in the dark, so it suits face recognition: point Howdy's `device_path` at the IR device.

The Kinect is started only while an app is streaming from one of the devices, and only the streams that are in use (colour, IR or both). It stops 5 seconds after the last app leaves, so the Kinect sits idle the rest of the time. This needs v4l2loopback 0.12 or newer with `exclusive_caps=1`, for example:

```bash
# /etc/modprobe.d/v4l2loopback.conf
options v4l2loopback devices=2 video_nr=10,11 card_label="Kinect v2 Color,Kinect v2 IR" exclusive_caps=1,1
```

Environment variables:

- `KINECT_IDLE_GRACE` - seconds to keep streaming after the last app leaves (default `5`)
- `KINECT_ALWAYS_ON=1` - stream all the time, as older versions did

With an older v4l2loopback that doesn't report app usage, it logs a message and streams all the time.

### Exposure control

`kinect2v4l2` creates `/run/kinect-webcam/exposure`, owned `root:video` with mode `0660`, so members of the `video` group can write it. Set `KINECT_EXPOSURE_GROUP` in the service environment to use a different group. About once a second it checks the file and, when it changes, applies the value as auto-exposure compensation (range `-2.0` to `2.0`, clamped). Useful in a dark room where a phone screen held up to the camera (e.g. to scan a QR code) looks pure white:

```bash
echo -1.5 > /run/kinect-webcam/exposure   # darken (underexpose)
echo 0 > /run/kinect-webcam/exposure      # restore the default
```

Each change is logged to the service journal. Values outside the range (even huge ones like `1e50`) are clamped. Anything that isn't a number, including `nan`, is ignored. If the file is deleted it is recreated.

The value is **not persistent**: it resets to `0` whenever the service restarts.

For safety, exposure control turns itself off (with one log line) if `/run/kinect-webcam` isn't a root-owned directory that only root can write to.

> **Note:** the prebuilt `camera/kinect2v4l2` binary in this repo predates this feature. Rebuild it from `camera/` before deploying:
> `g++ -O2 -std=c++17 kinect2v4l2.cpp -I/usr/local/include -L/usr/local/lib -lfreenect2 -o kinect2v4l2`

### Conversion test

The colour conversion (`camera/yuv_convert.h`) and the exposure-file parser (`camera/exposure_parse.h`) have a standalone check (no Kinect or libfreenect2 needed):

```bash
g++ -O2 -std=c++17 camera/test_yuv_convert.cpp -o /tmp/test_yuv_convert && /tmp/test_yuv_convert
```

## 🎙️ Audio Features

### Current (Basic USB Audio)
- 4-channel raw audio capture
- Very quiet (-20dB vs Windows)
- No directional processing

### Coming Soon (Software Beamforming)
- **Directional audio** - focus on speaker, reject noise
- **Auto gain** - normalizes quiet Kinect audio
- **Noise suppression** - reduces background sounds
- **Voice tracking** - follows active speaker
- **Low latency** - <20ms processing delay

## 📋 Requirements

### Hardware Setup

```mermaid
graph LR
    PC[PC<br/>USB 3.0] -->|USB Cable| ADAPTER[Kinect<br/>Adapter]
    ADAPTER -->|Proprietary| KINECT[Kinect v2]
    POWER[Power<br/>Supply] --> ADAPTER
    
    style PC fill:#4169E1,stroke:#333,stroke-width:2px,color:#fff
    style ADAPTER fill:#90EE90,stroke:#333,stroke-width:2px,color:#000
    style KINECT fill:#FFB6C1,stroke:#333,stroke-width:2px,color:#000
    style POWER fill:#FFD700,stroke:#333,stroke-width:2px,color:#000
```

### Hardware Requirements
- Xbox Kinect v2 (Xbox One version)
- Official Kinect Adapter for Windows (provides power)
- USB 3.0 port (blue port, rear panel preferred)

### Software
- Linux kernel 4.4+ (Ubuntu 20.04+ recommended)
- libfreenect2
- v4l2loopback
- JACK audio (for beamforming)

## 🔧 Installation

```bash
# Install dependencies
sudo apt install libfreenect2-dev v4l2loopback-dkms jackd2

# Clone repository
git clone https://github.com/BenGWeeks/openkinect-v2.git
cd openkinect-v2

# Run installer
./install.sh

# Enable service
sudo systemctl enable openkinect-v2
sudo systemctl start openkinect-v2
```

## 📁 Project Structure

```
openkinect-v2/
├── camera/          # Webcam functionality
├── audio/           # Beamforming and audio processing
├── scripts/         # Installation and utilities
├── services/        # Systemd integration
├── docs/            # Documentation
└── examples/        # Usage examples
```

## 🎯 Why This Project?

Existing Kinect v2 Linux support is fragmented:
- **libfreenect2** - Great for developers, but no easy webcam setup
- **No audio processing** - Microphone array potential wasted
- **Complex setup** - Multiple manual steps required
- **No integration** - Doesn't "just work" with apps

This project brings it all together in one easy-to-use package.

## 🚧 Development Status

### ✅ Completed
- Camera as V4L2 webcam device
- Systemd service integration
- Basic audio capture
- Installation scripts

### 🔄 In Progress
- Software beamforming implementation
- Audio enhancement pipeline
- GUI configuration tool

### 📋 Planned
- Depth camera access
- Skeletal tracking
- ROS integration
- GPU acceleration

## 🤝 Contributing

Contributions welcome! See [CONTRIBUTING.md](CONTRIBUTING.md) for guidelines.

Areas we need help:
- Testing on different Linux distributions
- Optimizing beamforming algorithms
- Documentation and tutorials
- GUI development

## 📚 Documentation

- [Installation Guide](docs/INSTALL.md)
- [Camera Setup](docs/CAMERA.md)
- [Audio Processing](docs/AUDIO.md)
- [Troubleshooting](docs/TROUBLESHOOTING.md)
- [Technical Details](docs/TECHNICAL.md)

## 🔗 Related Projects

- [libfreenect2](https://github.com/OpenKinect/libfreenect2) - Core Kinect v2 driver
- [pyroomacoustics](https://github.com/LCAV/pyroomacoustics) - Beamforming algorithms
- [v4l2loopback](https://github.com/umlaeute/v4l2loopback) - Virtual camera support

## 📄 License

MIT License - see [LICENSE](LICENSE) for details.

## 🙏 Acknowledgments

- OpenKinect community for libfreenect2
- Linux audio/video community
- Everyone who's struggled with Kinect on Linux

---

**Note**: This project is not affiliated with Microsoft. Kinect is a trademark of Microsoft Corporation.