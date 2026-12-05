#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace PhoneGateway {
void StartMediaBridge();
void StopMediaBridge();
void EnqueuePlaybackPcm(const std::vector<int16_t>& pcm, int sample_rate);
}  // namespace PhoneGateway
