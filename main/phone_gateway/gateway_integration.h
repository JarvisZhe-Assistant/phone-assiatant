#pragma once

#include <cstddef>

namespace PhoneGateway {
void Initialize();
void Tick();
bool GetStatusText(char* text, size_t capacity);
bool ConsumeConversationAction();
}  // namespace PhoneGateway
