#pragma once

#include "microreader/Input.h"
#include "microreader/display/DrawBuffer.h"

void wireless_transfer(microreader::DrawBuffer& buf, microreader::IDisplay& display,
                       microreader::IInputSource& input, bool available);
