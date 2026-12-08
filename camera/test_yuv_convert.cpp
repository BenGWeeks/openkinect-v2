// Standalone checks of the BGRX -> limited-range BT.601 YU12 conversion
// and the exposure control file parser.
// No libfreenect2 needed:
//   g++ -O2 -std=c++17 camera/test_yuv_convert.cpp -o /tmp/test_yuv_convert && /tmp/test_yuv_convert
#include "yuv_convert.h"
#include "exposure_parse.h"

#include <cstdio>
#include <vector>

static int failures = 0;

static void expect(const char* what, int got, int want) {
    if (got != want) {
        std::printf("FAIL %s: got %d, want %d\n", what, got, want);
        failures++;
    }
}

// Convert a 4x2 frame of one solid colour and check every output sample.
static void checkSolid(const char* name, int r, int g, int b, int wy, int wu, int wv) {
    const int w = 4, h = 2;
    std::vector<uint8_t> bgrx(w * h * 4);
    for (int p = 0; p < w * h; p++) {
        bgrx[p * 4 + 0] = (uint8_t)b;
        bgrx[p * 4 + 1] = (uint8_t)g;
        bgrx[p * 4 + 2] = (uint8_t)r;
        bgrx[p * 4 + 3] = 0xff;
    }
    std::vector<uint8_t> yuv(w * h * 3 / 2, 0);
    convertBGRXtoYUV420(bgrx.data(), yuv.data(), w, h);
    const uint8_t* y = yuv.data();
    const uint8_t* u = y + w * h;
    const uint8_t* v = u + w * h / 4;
    for (int i = 0; i < w * h; i++) expect(name, y[i], wy);
    for (int i = 0; i < w * h / 4; i++) {
        expect(name, u[i], wu);
        expect(name, v[i], wv);
    }
    std::printf("%-9s RGB(%3d,%3d,%3d) -> Y=%3d U=%3d V=%3d\n", name, r, g, b, y[0], u[0], v[0]);
}

int main() {
    checkSolid("black", 0, 0, 0, 16, 128, 128);
    checkSolid("white", 255, 255, 255, 235, 128, 128);
    checkSolid("mid-grey", 128, 128, 128, 126, 128, 128);
    checkSolid("red", 255, 0, 0, 82, 90, 240);

    // Chroma must average the 2x2 block, not sample its top-left pixel:
    // two red + two black pixels -> average RGB (127.5, 0, 0).
    {
        const uint8_t bgrx[2 * 2 * 4] = {
            0, 0, 255, 0xff,   0, 0, 0, 0xff,
            0, 0, 0, 0xff,     0, 0, 255, 0xff,
        };
        uint8_t yuv[2 * 2 * 3 / 2] = {0};
        convertBGRXtoYUV420(bgrx, yuv, 2, 2);
        expect("2x2 avg Y red", yuv[0], 82);
        expect("2x2 avg Y black", yuv[1], 16);
        expect("2x2 avg U", yuv[4], 109);
        expect("2x2 avg V", yuv[5], 184);
        std::printf("2x2 red/black block -> U=%d V=%d\n", yuv[4], yuv[5]);
    }

    // Exposure file parsing: clamp to [-2, 2], reject NaN/inf/junk/empty.
    {
        struct { const char* text; bool ok; float want; } cases[] = {
            {"0\n", true, 0.0f},      {"-1.5\n", true, -1.5f}, {"  1.25  ", true, 1.25f},
            {"5", true, 2.0f},         {"-9", true, -2.0f},      {"1e50", true, 2.0f},
            {"-1e500", true, -2.0f},   {"nan", false, 0},        {"inf", false, 0},
            {"abc", false, 0},         {"1.5x", false, 0},       {"", false, 0},
            {"\n", false, 0},
        };
        int parsed = 0;
        for (const auto& c : cases) {
            float v = 99.0f;
            bool ok = parseExposureValue(c.text, v);
            expect(c.text, ok, c.ok);
            if (ok && c.ok && v != c.want) {
                std::printf("FAIL parse \"%s\": got %g, want %g\n", c.text, v, c.want);
                failures++;
            }
            parsed++;
        }
        std::printf("exposure parser: %d cases checked\n", parsed);
    }

    if (failures) {
        std::printf("%d check(s) FAILED\n", failures);
        return 1;
    }
    std::printf("All checks passed\n");
    return 0;
}
