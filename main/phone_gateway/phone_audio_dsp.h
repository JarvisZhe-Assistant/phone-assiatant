// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace PhoneGateway {
// Exact-duration mono conversion. Downsampling integrates each destination
// sample interval instead of discarding every other source sample.
inline void ResamplePcm(const int16_t* in, size_t count, int16_t* out, size_t target) {
    if (!count || !target)
        return;
    for (size_t i = 0; i < target; ++i) {
        if (target >= count) {
            const size_t pos = i * count;
            const size_t a = pos / target;
            const size_t b = std::min(a + 1, count - 1);
            const int64_t fraction = pos % target;
            out[i] = static_cast<int16_t>(
                (int64_t(in[a]) * (target - fraction) + int64_t(in[b]) * fraction) / target);
        } else {
            const size_t begin = i * count, end = begin + count;
            int64_t sum = 0;
            for (size_t j = begin / target; j * target < end; ++j) {
                const size_t weight = std::min(end, (j + 1) * target) - std::max(begin, j * target);
                sum += int64_t(in[j]) * weight;
            }
            out[i] = static_cast<int16_t>(sum / count);
        }
    }
}
inline int16_t MixPcm(int16_t ai, int16_t phone) {
    return static_cast<int16_t>(std::clamp(int(ai) + int(phone), -32768, 32767));
}
// Boot-time vectors cover the actual 24 kHz board rate and both HFP rates.
inline bool AudioDspSelftest() {
    const int16_t source[] = {0, 1000, 2000, 3000, 4000, 5000};
    int16_t out[12]{};
    ResamplePcm(source, 6, out, 4);
    if (out[0] != 333 || out[1] != 1666 || out[2] != 3333 || out[3] != 4666)
        return false;
    ResamplePcm(source, 6, out, 2);
    if (out[0] != 1000 || out[1] != 4000)
        return false;
    ResamplePcm(source, 6, out, 12);
    if (out[0] != 0 || out[1] != 500 || out[10] != 5000 || out[11] != 5000)
        return false;
    return MixPcm(30000, 10000) == 32767 && MixPcm(-30000, -10000) == -32768 &&
           MixPcm(1234, -234) == 1000;
}
}  // namespace PhoneGateway
