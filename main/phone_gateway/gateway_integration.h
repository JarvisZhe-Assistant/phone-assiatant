#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace PhoneGateway {
void Initialize();
void Tick();
bool GetStatusText(char* text, size_t capacity);
bool ConsumeConversationAction();
void QueuePlaybackPcm(const std::vector<int16_t>& pcm, int sample_rate);
}  // namespace PhoneGateway
