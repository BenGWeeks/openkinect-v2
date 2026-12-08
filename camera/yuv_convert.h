// BGRX -> YU12 (planar YUV 4:2:0) conversion, limited-range BT.601.
//
// Consumers (Chromium, Zoom, ...) treat YU12 from a v4l2 device as limited
// range: Y in [16, 235], U/V in [16, 240]. Writing full-range Y (0-255)
// makes everything above ~235 clip to white, which washes out bright
// subjects such as phone screens. These are the standard integer BT.601
// studio-swing coefficients (no floating point in the hot loop).
#pragma once

#include <cstddef>
#include <cstdint>

// Width and height must be even (1920x1080 in practice).
inline void convertBGRXtoYUV420(const uint8_t* bgrx, uint8_t* yuv, int width, int height) {
    uint8_t* y = yuv;
    uint8_t* u = yuv + (width * height);
    uint8_t* v = u + (width * height / 4);
    const int cw = width / 2;

    for (int j = 0; j < height; j += 2) {
        const uint8_t* row0 = bgrx + (size_t)j * width * 4;
        const uint8_t* row1 = row0 + (size_t)width * 4;
        uint8_t* y0 = y + (size_t)j * width;
        uint8_t* y1 = y0 + width;
        uint8_t* ur = u + (size_t)(j / 2) * cw;
        uint8_t* vr = v + (size_t)(j / 2) * cw;

        for (int i = 0; i < width; i += 2) {
            const uint8_t* p00 = row0 + i * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = row1 + i * 4;
            const uint8_t* p11 = p10 + 4;

            // BGRX byte order
            int b00 = p00[0], g00 = p00[1], r00 = p00[2];
            int b01 = p01[0], g01 = p01[1], r01 = p01[2];
            int b10 = p10[0], g10 = p10[1], r10 = p10[2];
            int b11 = p11[0], g11 = p11[1], r11 = p11[2];

            y0[i]     = (uint8_t)(16 + ((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8));
            y0[i + 1] = (uint8_t)(16 + ((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8));
            y1[i]     = (uint8_t)(16 + ((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8));
            y1[i + 1] = (uint8_t)(16 + ((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8));

            // Chroma from the average of the 2x2 block: sum the four pixels
            // (x4) and fold the /4 into the shift (>> 8 becomes >> 10).
            int rs = r00 + r01 + r10 + r11;
            int gs = g00 + g01 + g10 + g11;
            int bs = b00 + b01 + b10 + b11;
            ur[i / 2] = (uint8_t)(128 + ((-38 * rs - 74 * gs + 112 * bs + 512) >> 10));
            vr[i / 2] = (uint8_t)(128 + ((112 * rs - 94 * gs - 18 * bs + 512) >> 10));
        }
    }
}
