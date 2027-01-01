// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>
//
// The headset of the controller, as a macOS sound output (48 kHz stereo) and
// input (24 kHz mono).

#pragma once

#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/usb/IOUSBHostInterface.h>

class ScufValorSpeakers;
class ScufValorMicrophone;

class ScufValorAudio : public IOAudioDevice {
    OSDeclareDefaultStructors(ScufValorAudio)

public:
    bool initHardware(IOService *provider) override;
    void free() override;

    // Call these after start(), and never from a USB completion
    bool addSpeakers(IOUSBHostInterface *interface, uint8_t endpoint, uint8_t headset);
    bool addMicrophone(IOUSBHostInterface *interface, uint8_t endpoint);
    void closeStreams();

private:
    ScufValorSpeakers *speakers;
    ScufValorMicrophone *microphone;
};
