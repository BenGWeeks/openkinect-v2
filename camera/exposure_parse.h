// Parse the exposure control file's content into a compensation value.
#pragma once

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>

// Accepts one number with optional surrounding whitespace. Out-of-range
// values (including overflow such as 1e50) are clamped to [-2, 2].
// Rejects empty input, junk, NaN and a literal "inf". Returns false if rejected.
inline bool parseExposureValue(const char* text, float& out) {
    char* end = nullptr;
    errno = 0;
    double v = std::strtod(text, &end);
    bool overflow = (errno == ERANGE);
    if (end == text || std::isnan(v)) return false;
    if (std::isinf(v) && !overflow) return false;  // literal "inf"
    while (*end && std::isspace((unsigned char)*end)) end++;
    if (*end != '\0') return false;
    out = (float)std::min(2.0, std::max(-2.0, v));
    return true;
}
