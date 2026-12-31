// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>
//
// The headset of the controller, as a macOS sound output (48 kHz stereo).

#pragma once

#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/usb/IOUSBHostInterface.h>
#include <IOKit/usb/IOUSBHostPipe.h>

class ScufValorAudioEngine;

class ScufValorAudio : public IOAudioDevice {
    OSDeclareDefaultStructors(ScufValorAudio)

public:
    bool initHardware(IOService *provider) override;
    void free() override;

    // Neither may be called from a USB completion
    bool startStream(IOUSBHostInterface *interface, IOUSBHostPipe *pipe, uint8_t receiver);
    void stopStream();

private:
    ScufValorAudioEngine *engine;
};
