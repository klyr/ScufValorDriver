// SPDX-License-Identifier: GPL-2.0-or-later
//
// Presents a SCUF Valor wired controller (1b1c:3a35) to macOS as an
// Xbox Wireless Controller (045e:0b13).
//
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>
//
// Parts of the controller protocol are adapted from these Linux drivers:
//
// xpad (drivers/input/joystick/xpad.c)
//   Copyright (c) 2002 Marko Friedemann <mfr@bmx-chemnitz.de>
//                 2004 Oliver Schwartz <Oliver.Schwartz@gmx.de>,
//                      Steven Toth <steve@toth.demon.co.uk>,
//                      Franz Lehner <franz@caos.at>,
//                      Ivan Hawkes <blackhawk@ivanhawkes.com>
//                 2005 Dominic Cerquetti <binary1230@yahoo.com>
//                 2006 Adam Buchbinder <adam.buchbinder@gmail.com>
//                 2007 Jan Kratochvil <honza@jikos.cz>
//                 2010 Christoph Fritz <chf.fritz@googlemail.com>
//
// xone (https://github.com/medusalix/xone)
//   Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/usb/IOUSBHostDevice.h>
#include <IOKit/usb/IOUSBHostInterface.h>
#include <IOKit/usb/IOUSBHostPipe.h>
#include <IOKit/usb/StandardUSB.h>

#include "Gip.h"
#include "ScufValorAudio.h"

#define LOG(fmt, ...) IOLog("ScufValorDriver: " fmt "\n", ##__VA_ARGS__)

static const uint32_t kInputSize = 64;
static const SInt32 kMaxReplies = 8;
static const uint32_t kIdentityMax = 2048;
static const uint32_t kMaxReadErrors = 5;
static const uint32_t kRumbleSize = 13;
static const uint32_t kRumbleStopMs = 10;    // two polls of the output endpoint
static const uint32_t kGuideBit = 1u << 16;
static const uint32_t kShareBit = 1u << 17;
static const uint32_t kShareFromEnd = 18;
static const uint32_t kShareMinSize = 36;    // below this, Share would overlap the sticks
static const uint32_t kHeaderSize = 4;
static const uint32_t kAnnounceSize = 28;
static const uint8_t kDataInterface = 0;
static const uint8_t kAudioInterface = 1;
static const uint8_t kAudioOff = 0;         // alternate settings of the audio interface
static const uint8_t kAudioOn = 1;
static const uint32_t kHeadsetDelayMs = 1000;       // xone waits this long between steps
static const uint32_t kHeadsetTimeoutMs = 3000;     // then go on without an answer

static const uint8_t kPowerOn[] = { 0x05, 0x20, 0x01, 0x01, 0x00 };
static const uint8_t kLedOn[]   = { 0x0a, 0x20, 0x02, 0x03, 0x00, 0x01, 0x14 };
static const uint8_t kAuthDone[] = { 0x06, 0x20, 0x03, 0x02, 0x01, 0x00 };  // from xpad

static IOPMPowerState kPowerStates[] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

// Headset setup, in order. An answer from the headset starts the next step early.
enum HeadsetStep : UInt32 {
    kHeadsetIdle,
    kHeadsetEnable,     // turn on the USB audio interface
    kHeadsetFormat,     // propose the audio format
    kHeadsetPower,
    kHeadsetPlay,       // set the volume and publish the sound output
    kHeadsetStop
};

// State bits follow input bytes 4 and 5; bit 16 is the Xbox button, bit 17 Share
struct Input {
    uint32_t state;
    int16_t lx, ly, rx, ry;     // up is positive
    uint16_t lt, rt;            // 0-1023
};

// D-pad bits to hat: 0 = centred, 1-8 clockwise from up
static const uint8_t kHats[16] = { 0,1,5,0, 7,8,6,0, 3,2,4,0, 0,0,0,0 };

// Input and output reports of the Xbox Series X controller over Bluetooth

static const uint8_t kXboxDescriptor[] = {
    0x05,0x01, 0x09,0x05, 0xA1,0x01, 0x85,0x01,
    // Left stick: X, Y (unsigned 16-bit, 0x8000 centred)
    0x09,0x01, 0xA1,0x00, 0x09,0x30, 0x09,0x31,
    0x15,0x00, 0x27,0xFF,0xFF,0x00,0x00, 0x95,0x02, 0x75,0x10, 0x81,0x02, 0xC0,
    // Right stick: Z, Rz
    0x09,0x01, 0xA1,0x00, 0x09,0x32, 0x09,0x35,
    0x15,0x00, 0x27,0xFF,0xFF,0x00,0x00, 0x95,0x02, 0x75,0x10, 0x81,0x02, 0xC0,
    // Triggers: Brake (LT), Accelerator (RT), 10-bit in 16-bit fields
    0x05,0x02, 0x09,0xC5, 0x15,0x00, 0x26,0xFF,0x03, 0x95,0x01, 0x75,0x0A, 0x81,0x02,
    0x15,0x00, 0x25,0x00, 0x75,0x06, 0x95,0x01, 0x81,0x03,
    0x05,0x02, 0x09,0xC4, 0x15,0x00, 0x26,0xFF,0x03, 0x95,0x01, 0x75,0x0A, 0x81,0x02,
    0x15,0x00, 0x25,0x00, 0x75,0x06, 0x95,0x01, 0x81,0x03,
    // Hat switch (1-8 clockwise from up, 0 = centred)
    0x05,0x01, 0x09,0x39, 0x15,0x01, 0x25,0x08, 0x35,0x00, 0x46,0x3B,0x01,
    0x66,0x14,0x00, 0x75,0x04, 0x95,0x01, 0x81,0x42,
    0x75,0x04, 0x95,0x01, 0x15,0x00, 0x25,0x00, 0x35,0x00, 0x45,0x00,
    0x65,0x00, 0x81,0x03,
    // Buttons 1-15: A, B, -, X, Y, -, LB, RB, -, -, View, Menu, Guide, L3, R3
    0x05,0x09, 0x19,0x01, 0x29,0x0F, 0x15,0x00, 0x25,0x01,
    0x75,0x01, 0x95,0x0F, 0x81,0x02,
    0x15,0x00, 0x25,0x00, 0x75,0x01, 0x95,0x01, 0x81,0x03,
    // Consumer Record (Share) + 7 bits padding
    0x05,0x0C, 0x09,0xB2, 0x15,0x00, 0x25,0x01, 0x95,0x01, 0x75,0x01, 0x81,0x02,
    0x15,0x00, 0x25,0x00, 0x75,0x07, 0x95,0x01, 0x81,0x03,
    // Output report 3: PID Set Effect Report for rumble
    0x05,0x0F, 0x09,0x21, 0x85,0x03, 0xA1,0x02,
    0x09,0x97, 0x15,0x00, 0x25,0x01, 0x75,0x04, 0x95,0x01, 0x91,0x02,
    0x15,0x00, 0x25,0x00, 0x75,0x04, 0x95,0x01, 0x91,0x03,
    0x09,0x70, 0x15,0x00, 0x25,0x64, 0x75,0x08, 0x95,0x04, 0x91,0x02,
    0x09,0x50, 0x66,0x01,0x10, 0x55,0x0E, 0x15,0x00, 0x26,0xFF,0x00,
    0x75,0x08, 0x95,0x01, 0x91,0x02,
    0x09,0xA7, 0x15,0x00, 0x26,0xFF,0x00, 0x75,0x08, 0x95,0x01, 0x91,0x02,
    0x65,0x00, 0x55,0x00, 0x09,0x7C, 0x15,0x00, 0x26,0xFF,0x00,
    0x75,0x08, 0x95,0x01, 0x91,0x02,
    0xC0,
    0xC0
};

struct __attribute__((packed)) XboxReport {
    uint8_t id;
    uint16_t lx, ly, rx, ry;    // unsigned 16-bit, 0x8000 centred
    uint16_t lt, rt;            // 10-bit, 0..1023
    uint8_t hat;                // 0 centred, 1-8 clockwise from up
    uint16_t buttons;           // 15 button usages + padding bit
    uint8_t share;
};
static_assert(sizeof(XboxReport) == 17, "unexpected Xbox report layout");

static XboxReport buildReport(const Input &in)
{
    // State bit for each HID button 1-15, -1 = unused
    static const int8_t source[15] = { 4, 5, -1, 6, 7, -1, 12, 13, -1, -1, 3, 2, 16, 14, 15 };
    XboxReport r = {};
    r.id = 0x01;
    for (int i = 0; i < 15; i++) {
        if (source[i] >= 0 && (in.state & (1u << source[i]))) {
            r.buttons = static_cast<uint16_t>(r.buttons | (1u << i));
        }
    }
    r.hat = kHats[(in.state >> 8) & 0x0f];
    r.lx = static_cast<uint16_t>(0x8000 + in.lx);
    r.ly = static_cast<uint16_t>(0x7fff - in.ly);       // up is low
    r.rx = static_cast<uint16_t>(0x8000 + in.rx);
    r.ry = static_cast<uint16_t>(0x7fff - in.ry);
    r.lt = in.lt > 1023 ? 1023 : in.lt;                // 10-bit fields
    r.rt = in.rt > 1023 ? 1023 : in.rt;
    r.share = (in.state & kShareBit) ? 1 : 0;
    return r;
}

// ---- HID device -------------------------------------------------------------

class ScufValorDriver;

class ScufValorGamepad : public IOHIDDevice {
    OSDeclareDefaultStructors(ScufValorGamepad)

public:
    ScufValorDriver *owner = nullptr;

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType,
                       IOOptionBits options) override;
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType,
                       IOOptionBits options, UInt32 completionTimeout,
                       IOHIDCompletion *completion) override;

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        *out = IOBufferMemoryDescriptor::withBytes(kXboxDescriptor, sizeof(kXboxDescriptor), kIODirectionOut);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    // "USB" would make SDL expect the wired protocol instead of HID
    OSString *newTransportString() const override { return OSString::withCString("Bluetooth"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Microsoft"); }
    OSString *newProductString() const override { return OSString::withCString("Xbox Wireless Controller"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x045E, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x0B13, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x05, 32); }
};

OSDefineMetaClassAndStructors(ScufValorGamepad, IOHIDDevice)

// ---- USB driver -------------------------------------------------------------

class ScufValorDriver : public IOService {
    OSDeclareDefaultStructors(ScufValorDriver)

public:
    bool start(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long ordinal, IOService *whatDevice) override;
    void setRumble(uint8_t strong, uint8_t weak);

private:
    IOUSBHostDevice *device;
    IOUSBHostInterface *interface;
    IOUSBHostInterface *audioInterface;     // null if the controller has none
    uint8_t speakerEndpoint;                // 0 if there is none
    uint8_t microphoneEndpoint;             // 0 if there is none
    IOWorkLoop *headsetLoop;                // every headset step runs on it
    IOTimerEventSource *headsetTimer;
    volatile UInt32 headsetStep;
    uint8_t headset;                        // sender number of the headset
    uint8_t headsetFormats[2];              // microphone, headphones
    ScufValorAudio *audio;
    IOUSBHostPipe *inPipe;
    IOUSBHostPipe *outPipe;
    IOBufferMemoryDescriptor *inBuffer;
    IOBufferMemoryDescriptor *reportBuffer;
    IOUSBHostCompletion inCompletion;
    ScufValorGamepad *gamepad;
    Input input;
    XboxReport lastSent;
    uint32_t readErrors;
    volatile SInt32 pendingReplies;
    uint8_t identity[kIdentityMax];         // description of a sender, received in chunks
    uint32_t identitySize;                  // 0 when no transfer is in progress
    uint8_t identitySender;
    bool accessoryDescribed;
    bool closing;
    bool asleep;
    IOBufferMemoryDescriptor *rumbleBuffer;
    volatile UInt32 rumbleBusy;     // 1 while the controller has not taken rumbleBuffer
    volatile UInt32 rumbleWanted;   // strong motor, then weak motor in the next byte
    UInt32 rumbleSent;
    uint8_t rumbleSeq;
    IOLock *lock;               // sleep/wake and teardown
    IOLock *rumbleLock;         // rumble against sleep and teardown

    bool setUp();
    void shutDown();
    IOUSBHostInterface *copyInterface(uint8_t number);
    bool findPipes();
    void findAudio();
    void publishEndpoint(const char *name, const StandardUSB::EndpointDescriptor *ep);
    void sendRumble();
    IOReturn queueRead();
    void handleReport(const uint8_t *data, uint32_t length);
    void publishIdentity(const uint8_t *payload);
    void handleGip(const uint8_t *data, uint32_t length);
    void requestIdentity(uint8_t sender);
    void addHeadset(uint8_t sender, const uint8_t *payload, uint32_t length);
    void forgetHeadset();
    void handleAudio(uint8_t sender, const uint8_t *payload, uint32_t length);
    void scheduleHeadset(HeadsetStep step, uint32_t delayMs);
    void runHeadsetStep();
    bool startAudio();
    void stopAudio();
    void stopTraffic();
    void resetController();
    void sendAck(const GipHeader &header, uint32_t remaining);
    void reply(const uint8_t *data, uint32_t length);
    ScufValorGamepad *createGamepad();
    void postReport();
    static void readDone(void *owner, void *parameter, IOReturn status, uint32_t bytes);
    static void replyDone(void *owner, void *parameter, IOReturn status, uint32_t bytes);
    static void rumbleDone(void *owner, void *parameter, IOReturn status, uint32_t bytes);
};

OSDefineMetaClassAndStructors(ScufValorDriver, IOService)

// Chrome's Xbox haptic path sends report 0x03 with 8-bit motor magnitudes:
// { 03, 0f, left-trigger, right-trigger, strong, weak, ff, 00, 01 }.
IOReturn ScufValorGamepad::setReport(IOMemoryDescriptor *report,
                                     IOHIDReportType reportType,
                                     IOOptionBits options)
{
    if (reportType != kIOHIDReportTypeOutput) {
        return kIOReturnUnsupported;
    }
    if (!owner) {
        return kIOReturnNotAttached;
    }
    const uint8_t reportID = static_cast<uint8_t>(options & 0xff);
    if (reportID != 0x03 || !report) {
        return kIOReturnUnsupported;
    }

    uint8_t bytes[9] = {};
    const IOByteCount length = report->getLength();
    const IOByteCount wanted = length < sizeof(bytes) ? length : sizeof(bytes);
    if (wanted < 6) {
        return kIOReturnBadArgument;
    }
    if (report->readBytes(0, bytes, wanted) != wanted) {
        return kIOReturnError;
    }

    if (bytes[0] != 0x03) {
        return kIOReturnBadArgument;
    }
    // Chrome ends the report with 0x01 and uses 0-255; SDL (Steam) uses 0-100
    if (bytes[8] != 0x01) {
        for (int i = 4; i <= 5; i++) {
            bytes[i] = static_cast<uint8_t>((bytes[i] > 100 ? 100 : bytes[i]) * 255 / 100);
        }
    }
    owner->setRumble(bytes[4], bytes[5]);
    return kIOReturnSuccess;
}

// Asynchronous path: same work, then tell the caller it finished
IOReturn ScufValorGamepad::setReport(IOMemoryDescriptor *report,
                                     IOHIDReportType reportType,
                                     IOOptionBits options,
                                     UInt32,
                                     IOHIDCompletion *completion)
{
    const IOReturn result = setReport(report, reportType, options);
    if (result == kIOReturnSuccess && completion && completion->action) {
        completion->action(completion->target, completion->parameter, result, 0);
    }
    return result;
}

bool ScufValorDriver::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    lock = IOLockAlloc();
    rumbleLock = IOLockAlloc();
    device = OSDynamicCast(IOUSBHostDevice, provider);
    if (!lock || !rumbleLock || !device || !setUp()) {
        shutDown();
        IOService::stop(provider);
        return false;
    }
    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, kPowerStates, 2);
    LOG("ready as Xbox Wireless Controller (045e:0b13)");
    registerService();
    return true;
}

bool ScufValorDriver::setUp()
{
    if (!device->open(this) || device->setConfiguration(1) != kIOReturnSuccess) {
        LOG("could not open the device");
        return false;
    }

    interface = copyInterface(kDataInterface);
    if (!interface || !interface->open(this) || !findPipes()) {
        LOG("could not set up interface 0");
        return false;
    }
    findAudio();

    inBuffer = IOBufferMemoryDescriptor::withCapacity(kInputSize, kIODirectionIn);
    reportBuffer = IOBufferMemoryDescriptor::withCapacity(sizeof(XboxReport), kIODirectionInOut);
    rumbleBuffer = interface->createIOBuffer(kIODirectionOut, kRumbleSize);
    if (!inBuffer || !reportBuffer || !rumbleBuffer) {
        return false;
    }
    gamepad = createGamepad();
    if (!gamepad) {
        return false;
    }
    inCompletion.owner = this;
    inCompletion.action = &ScufValorDriver::readDone;
    inCompletion.parameter = nullptr;

    if (queueRead() != kIOReturnSuccess) {
        return false;
    }
    reply(kPowerOn, sizeof(kPowerOn));
    reply(kLedOn, sizeof(kLedOn));
    reply(kAuthDone, sizeof(kAuthDone));
    return true;
}

IOUSBHostInterface *ScufValorDriver::copyInterface(uint8_t number)
{
    OSIterator *iterator = device->getChildIterator(gIOServicePlane);
    if (!iterator) {
        return nullptr;
    }

    IOUSBHostInterface *result = nullptr;
    while (OSObject *child = iterator->getNextObject()) {
        IOUSBHostInterface *found = OSDynamicCast(IOUSBHostInterface, child);
        if (found && found->getInterfaceDescriptor()->bInterfaceNumber == number) {
            found->retain();
            result = found;
            break;
        }
    }
    iterator->release();
    return result;
}

void ScufValorDriver::publishEndpoint(const char *name, const StandardUSB::EndpointDescriptor *ep)
{
    const uint8_t speed = device->getSpeed();
    char key[32];

    snprintf(key, sizeof(key), "%sEndpoint", name);
    setProperty(key, ep->bEndpointAddress, 8);
    snprintf(key, sizeof(key), "%sPacketSize", name);
    setProperty(key, StandardUSB::getEndpointMaxPacketSize(speed, ep), 16);
    snprintf(key, sizeof(key), "%sIntervalMs", name);
    setProperty(key, StandardUSB::getEndpointIntervalFrames(speed, ep), 32);
}

// The gamepad works without audio, so nothing here is fatal
void ScufValorDriver::findAudio()
{
    audioInterface = copyInterface(kAudioInterface);
    if (!audioInterface) {
        LOG("no audio interface");
        return;
    }
    if (!audioInterface->open(this)) {
        LOG("could not open the audio interface");
        OSSafeReleaseNULL(audioInterface);
        return;
    }

    const StandardUSB::ConfigurationDescriptor *config = audioInterface->getConfigurationDescriptor();
    const StandardUSB::InterfaceDescriptor *iface = nullptr;
    while ((iface = StandardUSB::getNextInterfaceDescriptor(
                config, reinterpret_cast<const StandardUSB::Descriptor *>(iface)))) {
        if (iface->bInterfaceNumber == kAudioInterface && iface->bAlternateSetting == kAudioOn) {
            break;
        }
    }
    if (!iface) {
        LOG("the audio interface has no active setting");
        return;
    }

    const StandardUSB::EndpointDescriptor *ep = nullptr;
    while ((ep = StandardUSB::getNextEndpointDescriptor(
                config, iface, reinterpret_cast<const StandardUSB::Descriptor *>(ep)))) {
        if ((ep->bmAttributes & 0x03) != 0x01) {
            continue;   // not an isochronous endpoint
        }
        const bool isInput = ep->bEndpointAddress & 0x80;
        publishEndpoint(isInput ? "AudioInput" : "AudioOutput", ep);
        (isInput ? microphoneEndpoint : speakerEndpoint) = ep->bEndpointAddress;
    }

    headsetLoop = IOWorkLoop::workLoop();
    headsetTimer = IOTimerEventSource::timerEventSource(
        this, [](OSObject *owner, IOTimerEventSource *) {
            static_cast<ScufValorDriver *>(owner)->runHeadsetStep();
        });
    if (!headsetLoop || !headsetTimer ||
        headsetLoop->addEventSource(headsetTimer) != kIOReturnSuccess) {
        LOG("could not prepare for a headset");
        OSSafeReleaseNULL(headsetTimer);
        OSSafeReleaseNULL(headsetLoop);
    }
}

bool ScufValorDriver::findPipes()
{
    const StandardUSB::ConfigurationDescriptor *config = interface->getConfigurationDescriptor();
    const StandardUSB::InterfaceDescriptor *iface = interface->getInterfaceDescriptor();
    const StandardUSB::EndpointDescriptor *ep = nullptr;
    const uint8_t speed = device->getSpeed();

    setProperty("MaxPowerMa", StandardUSB::getConfigurationMaxPowerMilliAmps(speed, config), 32);

    while ((ep = StandardUSB::getNextEndpointDescriptor(
                config, iface,
                reinterpret_cast<const StandardUSB::Descriptor *>(ep)))) {
        if ((ep->bmAttributes & 0x03) != 0x03) {
            continue;   // not an interrupt endpoint
        }
        const bool isInput = ep->bEndpointAddress & 0x80;
        IOUSBHostPipe **slot = isInput ? &inPipe : &outPipe;
        if (*slot) {
            continue;
        }
        *slot = interface->copyPipe(ep->bEndpointAddress);

        publishEndpoint(isInput ? "Input" : "Output", ep);
    }
    return inPipe && outPipe;
}

void ScufValorDriver::setRumble(uint8_t strong, uint8_t weak)
{
    const uint8_t s = static_cast<uint8_t>((static_cast<uint32_t>(strong) * 100u + 127u) / 255u);
    const uint8_t w = static_cast<uint8_t>((static_cast<uint32_t>(weak) * 100u + 127u) / 255u);
    IOLockLock(rumbleLock);
    if (!closing && !asleep) {
        rumbleWanted = s | (static_cast<UInt32>(w) << 8);
        sendRumble();
    }
    IOLockUnlock(rumbleLock);
}

// Never waits. If the controller is slow, rumbleDone() sends the latest value.
void ScufValorDriver::sendRumble()
{
    if (!OSCompareAndSwap(0, 1, &rumbleBusy)) {
        return;
    }
    const UInt32 wanted = rumbleWanted;
    rumbleSent = wanted;
    if (++rumbleSeq == 0) {
        rumbleSeq = 1;
    }
    // GIP rumble packet: 0-100 magnitudes for the left (strong) and right (weak) motors
    const uint8_t packet[kRumbleSize] = {
        0x09, 0x00, rumbleSeq, 0x09, 0x00, 0x0F, 0x00, 0x00,
        static_cast<uint8_t>(wanted), static_cast<uint8_t>(wanted >> 8), 0xFF, 0x00, 0xEB
    };
    memcpy(rumbleBuffer->getBytesNoCopy(), packet, sizeof(packet));

    IOUSBHostCompletion completion = {};
    completion.owner = this;
    completion.action = &ScufValorDriver::rumbleDone;
    if (outPipe->io(rumbleBuffer, sizeof(packet), &completion, 0) != kIOReturnSuccess) {
        OSCompareAndSwap(1, 0, &rumbleBusy);
    }
}

void ScufValorDriver::rumbleDone(void *owner, void *, IOReturn status, uint32_t)
{
    ScufValorDriver *self = static_cast<ScufValorDriver *>(owner);
    OSCompareAndSwap(1, 0, &self->rumbleBusy);
    if (status != kIOReturnAborted && self->rumbleWanted != self->rumbleSent) {
        self->sendRumble();
    }
}

IOReturn ScufValorDriver::queueRead()
{
    return inPipe->io(inBuffer, kInputSize, &inCompletion, 0);
}

void ScufValorDriver::readDone(void *owner, void *, IOReturn status, uint32_t bytes)
{
    ScufValorDriver *self = static_cast<ScufValorDriver *>(owner);
    if (self->closing || self->asleep || status == kIOReturnAborted) {
        return;
    }
    if (status == kIOReturnSuccess) {
        self->readErrors = 0;
        self->handleReport(static_cast<const uint8_t *>(self->inBuffer->getBytesNoCopy()), bytes);
    } else {
        LOG("read error 0x%08x", status);
        if (++self->readErrors > kMaxReadErrors) {
            LOG("giving up, replug the controller");
            return;
        }
    }
    if (self->queueRead() != kIOReturnSuccess) {
        LOG("could not queue read, replug the controller");
    }
}

// GIP announce payload: address at 0, firmware version at 12, hardware at 20
void ScufValorDriver::publishIdentity(const uint8_t *payload)
{
    char text[24];      // "65535.65535.65535.65535"
    auto setVersion = [&](const char *key, const uint8_t *v) {
        snprintf(text, sizeof(text), "%u.%u.%u.%u", v[0] | (v[1] << 8), v[2] | (v[3] << 8),
                 v[4] | (v[5] << 8), v[6] | (v[7] << 8));
        setProperty(key, text);
    };
    setVersion("FirmwareVersion", payload + 12);
    setVersion("HardwareVersion", payload + 20);

    snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", payload[0], payload[1],
             payload[2], payload[3], payload[4], payload[5]);
    setProperty("ControllerAddress", text);
}

void ScufValorDriver::handleReport(const uint8_t *data, uint32_t length)
{
    if (length >= kHeaderSize && (data[1] & kGipSenderMask) != 0) {
        handleGip(data, length);
        return;
    }

    if (length >= kHeaderSize + kAnnounceSize && data[0] == kGipAnnounce &&
        data[3] == kAnnounceSize) {
        publishIdentity(data + kHeaderSize);
        return;
    }

    if (length >= 5 && data[0] == 0x07) {           // Xbox button
        if (data[1] == 0x30) {
            GipHeader header;
            if (gipReadHeader(data, length, header)) {
                sendAck(header, 0);
            }
        }
        input.state = (input.state & ~kGuideBit) | ((data[4] & 0x01) ? kGuideBit : 0);
    } else if (length >= 18 && data[0] == 0x20) {   // everything else
        auto read = [data](int offset) {
            return static_cast<int16_t>(data[offset] | (data[offset + 1] << 8));
        };
        const bool share = length >= kShareMinSize && (data[length - kShareFromEnd] & 0x01);
        input.state = (input.state & kGuideBit) | ((data[4] | (data[5] << 8)) & 0xfffc) |
                      (share ? kShareBit : 0);
        input.lt = static_cast<uint16_t>(read(6));
        input.rt = static_cast<uint16_t>(read(8));
        input.lx = read(10);
        input.ly = read(12);
        input.rx = read(14);
        input.ry = read(16);
    } else {
        return;
    }

    postReport();
}

// Only called while reads are running or, for sleep, after they are aborted
void ScufValorDriver::postReport()
{
    const XboxReport report = buildReport(input);
    if (!gamepad || memcmp(&report, &lastSent, sizeof(report)) == 0) {
        return;
    }
    if (reportBuffer->writeBytes(0, &report, sizeof(report)) != sizeof(report)) {
        return;
    }
    const IOReturn result = gamepad->handleReport(reportBuffer, kIOHIDReportTypeInput);
    if (result != kIOReturnSuccess) {
        LOG("handleReport: 0x%08x", result);
        return;
    }
    lastSent = report;
}

ScufValorGamepad *ScufValorDriver::createGamepad()
{
    ScufValorGamepad *pad = OSTypeAlloc(ScufValorGamepad);
    if (!pad) {
        return nullptr;
    }
    if (!pad->init()) {
        pad->release();
        return nullptr;
    }
    pad->owner = this;
    if (!pad->attach(this)) {
        pad->release();
        return nullptr;
    }
    if (!pad->start(this)) {
        pad->detach(this);
        pad->release();
        return nullptr;
    }
    return pad;
}

void ScufValorDriver::handleGip(const uint8_t *data, uint32_t length)
{
    GipHeader header;
    if (!gipReadHeader(data, length, header)) {
        return;
    }
    const uint8_t sender = header.options & kGipSenderMask;
    const uint8_t *payload = data + header.size;
    const bool isIdentity = header.command == kGipIdentify;

    if (isIdentity && (header.options & kGipChunkStart)) {
        identitySize = header.offset <= kIdentityMax ? header.offset : 0;
        identitySender = sender;
        if (identitySize == 0) {
            LOG("unexpected description size: %u", header.offset);
        }
    }
    if (header.options & kGipChunkStart) {
        header.offset = 0;      // it was the total length
    }

    const bool inTransfer = isIdentity && identitySize != 0 && sender == identitySender;
    const uint32_t end = header.offset + header.length;
    if (header.options & kGipNeedsAck) {
        sendAck(header, inTransfer && end < identitySize ? identitySize - end : 0);
    }

    if (header.options & kGipChunk) {
        if (!inTransfer || end > identitySize) {
            return;
        }
        if (header.length != 0) {
            memcpy(identity + header.offset, payload, header.length);
            return;
        }
        // An empty chunk ends the transfer
        addHeadset(sender, identity, identitySize);
        identitySize = 0;
        return;
    }

    if (isIdentity) {
        addHeadset(sender, payload, header.length);
    } else if (header.command == kGipAnnounce) {
        forgetHeadset();
        requestIdentity(sender);
    } else if (header.command == kGipStatus && header.length >= 1) {
        if (!(payload[0] & kGipConnected)) {
            forgetHeadset();
        } else if (!accessoryDescribed && identitySize == 0) {
            requestIdentity(sender);    // its announce or its description was missed
        }
    } else if (header.command == kGipAudio) {
        handleAudio(sender, payload, header.length);
    }
}

void ScufValorDriver::requestIdentity(uint8_t sender)
{
    const uint8_t request[] = { kGipIdentify, static_cast<uint8_t>(kGipInternal | sender), 0x01, 0x00 };
    reply(request, sizeof(request));
}

void ScufValorDriver::addHeadset(uint8_t sender, const uint8_t *payload, uint32_t length)
{
    accessoryDescribed = true;

    uint8_t count = 0;
    const uint8_t *formats = gipAudioFormats(payload, length, count);
    if (!formats) {
        LOG("accessory without audio");
        return;
    }
    setProperty("HeadsetFormats", const_cast<uint8_t *>(formats), count * 2u);

    for (uint8_t i = 0; i < count; i++) {
        if (formats[2 * i + 1] != kGipStereo48k) {
            continue;
        }
        headset = sender;
        headsetFormats[0] = formats[2 * i];
        headsetFormats[1] = formats[2 * i + 1];
        scheduleHeadset(kHeadsetEnable, 0);
        return;
    }
    LOG("the headset does not support 48 kHz stereo");
}

void ScufValorDriver::forgetHeadset()
{
    accessoryDescribed = false;
    identitySize = 0;
    removeProperty("HeadsetFormats");
    scheduleHeadset(kHeadsetStop, 0);
}

void ScufValorDriver::handleAudio(uint8_t sender, const uint8_t *payload, uint32_t length)
{
    if (sender != headset || length < 1) {
        return;
    }

    // Each answer counts only while it is awaited: the next step is then pending
    if (payload[0] == kGipAudioFormat && length >= 3 && headsetStep == kHeadsetPower) {
        if (payload[1] != headsetFormats[0] || payload[2] != headsetFormats[1]) {
            LOG("the headset wants format %02x/%02x", payload[1], payload[2]);
            scheduleHeadset(kHeadsetStop, 0);
            return;
        }
        scheduleHeadset(kHeadsetPower, kHeadsetDelayMs);
    } else if (payload[0] == kGipAudioVolume && headsetStep == kHeadsetPlay) {
        scheduleHeadset(kHeadsetPlay, 0);
    }
}

void ScufValorDriver::scheduleHeadset(HeadsetStep step, uint32_t delayMs)
{
    if (!headsetTimer || closing || asleep) {
        return;
    }
    headsetStep = step;
    headsetTimer->setTimeoutMS(delayMs);
}

// On headsetLoop, where blocking is allowed
void ScufValorDriver::runHeadsetStep()
{
    if (closing || asleep) {
        return;
    }
    const UInt32 step = headsetStep;
    const uint8_t options = kGipInternal | headset;
    UInt32 next = kHeadsetIdle;
    uint32_t delayMs = 0;

    switch (step) {
    case kHeadsetEnable: {
        stopAudio();
        const IOReturn result = audioInterface->selectAlternateSetting(kAudioOn);
        if (result != kIOReturnSuccess) {
            LOG("could not turn audio on: 0x%08x", result);
            setProperty("HeadsetState", "USB audio failed");
            break;
        }
        setProperty("HeadsetState", "USB audio on");
        next = kHeadsetFormat;
        delayMs = kHeadsetDelayMs;
        break;
    }
    case kHeadsetFormat: {
        const uint8_t packet[] = { kGipAudio, options, 0x01, 0x03,
                                   kGipAudioFormat, headsetFormats[0], headsetFormats[1] };
        reply(packet, sizeof(packet));
        setProperty("HeadsetState", "format proposed");
        next = kHeadsetPower;
        delayMs = kHeadsetTimeoutMs;
        break;
    }
    case kHeadsetPower: {
        const uint8_t packet[] = { kGipPower, options, 0x02, 0x01, 0x00 };
        reply(packet, sizeof(packet));
        setProperty("HeadsetState", "powered on");
        next = kHeadsetPlay;
        delayMs = kHeadsetTimeoutMs;
        break;
    }
    case kHeadsetPlay: {
        // Not muted, then headphones, chat and microphone levels. macOS sets the volume.
        const uint8_t packet[] = { kGipAudio, options, 0x03, 0x08,
                                   kGipAudioVolume, 0x04, 100, 50, 100, 0x00, 0x00, 0x00 };
        reply(packet, sizeof(packet));
        const bool ok = startAudio();
        setProperty("HeadsetState", ok ? "ready" : "sound output failed");
        break;
    }
    case kHeadsetStop:
        stopAudio();
        removeProperty("HeadsetState");
        break;
    default:
        return;
    }

    // Unless the headset came, went or answered in the meantime
    if (OSCompareAndSwap(step, next, &headsetStep) && next != kHeadsetIdle) {
        headsetTimer->setTimeoutMS(delayMs);
    }
}

bool ScufValorDriver::startAudio()
{
    if (audio) {
        return true;    // the headset can report its volume twice
    }
    if (speakerEndpoint == 0) {
        return false;
    }

    audio = OSTypeAlloc(ScufValorAudio);
    if (!audio || !audio->init(nullptr) || !audio->attach(this)) {
        OSSafeReleaseNULL(audio);
        return false;
    }
    if (!audio->start(this)) {
        LOG("could not create the sound device");
        audio->detach(this);
        OSSafeReleaseNULL(audio);
        return false;
    }

    if (!audio->addSpeakers(audioInterface, speakerEndpoint, headset)) {
        stopAudio();
        return false;
    }

    // The headphones work without it
    if (microphoneEndpoint == 0 || headsetFormats[0] != kGipMono24k ||
        !audio->addMicrophone(audioInterface, microphoneEndpoint)) {
        LOG("no microphone");
    }
    return true;
}

// On headsetLoop. Safe to call more than once.
void ScufValorDriver::stopAudio()
{
    if (!audio) {
        return;
    }
    audio->closeStreams();
    audio->terminate();
    OSSafeReleaseNULL(audio);
    audioInterface->selectAlternateSetting(kAudioOff);     // fails if unplugged
}

void ScufValorDriver::sendAck(const GipHeader &header, uint32_t remaining)
{
    const uint8_t options = kGipInternal | (header.options & kGipSenderMask);
    const uint32_t received = header.offset + header.length;
    const uint8_t ack[] = {
        kGipAcknowledge, options, header.sequence, 0x09,
        0x00, header.command, options,
        static_cast<uint8_t>(received), static_cast<uint8_t>(received >> 8), 0x00, 0x00,
        static_cast<uint8_t>(remaining), static_cast<uint8_t>(remaining >> 8)
    };
    reply(ack, sizeof(ack));
}

// Never waits, or a silent controller would block the boot. The limit bounds
// memory use if the controller stops accepting data.
void ScufValorDriver::reply(const uint8_t *data, uint32_t length)
{
    if (pendingReplies >= kMaxReplies) {
        LOG("too many replies pending");
        return;
    }
    IOBufferMemoryDescriptor *buffer =
        IOBufferMemoryDescriptor::withBytes(data, length, kIODirectionOut);
    if (!buffer) {
        return;
    }

    IOUSBHostCompletion completion = {};
    completion.owner = this;
    completion.action = &ScufValorDriver::replyDone;
    completion.parameter = buffer;

    OSIncrementAtomic(&pendingReplies);
    if (outPipe->io(buffer, length, &completion, 0) != kIOReturnSuccess) {
        LOG("could not queue a packet");
        OSDecrementAtomic(&pendingReplies);
        buffer->release();
    }
}

void ScufValorDriver::replyDone(void *owner, void *parameter, IOReturn, uint32_t)
{
    OSDecrementAtomic(&static_cast<ScufValorDriver *>(owner)->pendingReplies);
    static_cast<IOBufferMemoryDescriptor *>(parameter)->release();
}

static void abortPipe(IOUSBHostPipe *pipe)
{
    const IOReturn result = pipe->abort(IOUSBHostIOSource::kAbortSynchronous);
    if (result != kIOReturnSuccess) {
        LOG("abort: 0x%08x", result);
    }
}

// Set `closing` or `asleep` first, so that nothing new starts. The order matters:
// reads trigger headset steps, and those use the other pipes.
void ScufValorDriver::stopTraffic()
{
    if (outPipe && rumbleBuffer) {
        IOLockLock(rumbleLock);
        rumbleWanted = 0;
        sendRumble();
        IOLockUnlock(rumbleLock);
    }
    if (inPipe) {
        abortPipe(inPipe);
    }
    if (headsetLoop) {
        // Waits for a step in progress, which may have set the timer again
        headsetLoop->runAction([](OSObject *owner, void *, void *, void *, void *) {
            ScufValorDriver *self = static_cast<ScufValorDriver *>(owner);
            self->headsetTimer->cancelTimeout();
            self->stopAudio();
            return kIOReturnSuccess;
        }, this);
    }
    if (outPipe) {
        IOSleep(kRumbleStopMs);
        abortPipe(outPipe);
    }
}

// The controller can stay silent after sleep until it is replugged. A reset does
// the same. It ends this driver, so it runs on a thread that holds no lock.
void ScufValorDriver::resetController()
{
    thread_t thread;
    device->retain();
    const kern_return_t result = kernel_thread_start([](void *parameter, wait_result_t) {
        IOUSBHostDevice *target = static_cast<IOUSBHostDevice *>(parameter);
        const IOReturn status = target->reset();
        if (status != kIOReturnSuccess) {
            LOG("could not reset after sleep: 0x%08x, replug the controller", status);
        }
        target->release();
        thread_terminate(current_thread());
    }, device, &thread);

    if (result != KERN_SUCCESS) {
        LOG("could not reset after sleep, replug the controller");
        device->release();
        return;
    }
    thread_deallocate(thread);
}

IOReturn ScufValorDriver::setPowerState(unsigned long ordinal, IOService *)
{
    IOLockLock(lock);
    if (!closing && ordinal == 0 && !asleep) {
        asleep = true;
        stopTraffic();
        input = Input{};            // nothing stays held across sleep
        postReport();
    } else if (!closing && ordinal != 0 && asleep) {
        // `asleep` stays set: the reset replaces this driver with a new one
        resetController();
    }
    IOLockUnlock(lock);
    return kIOPMAckImplied;
}

// Safe to call more than once
void ScufValorDriver::shutDown()
{
    if (lock) IOLockLock(lock);
    closing = true;
    stopTraffic();
    if (headsetLoop) {
        headsetLoop->removeEventSource(headsetTimer);
        OSSafeReleaseNULL(headsetTimer);
        OSSafeReleaseNULL(headsetLoop);
    }
    OSSafeReleaseNULL(inPipe);
    OSSafeReleaseNULL(outPipe);
    if (gamepad) {
        gamepad->terminate();
        OSSafeReleaseNULL(gamepad);
    }
    OSSafeReleaseNULL(inBuffer);
    OSSafeReleaseNULL(reportBuffer);
    OSSafeReleaseNULL(rumbleBuffer);
    if (audioInterface) {
        audioInterface->close(this);
        OSSafeReleaseNULL(audioInterface);
    }
    if (interface) {
        interface->close(this);
        OSSafeReleaseNULL(interface);
    }
    if (device) {
        device->close(this);
        device = nullptr;
    }
    if (lock) IOLockUnlock(lock);
}

bool ScufValorDriver::willTerminate(IOService *provider, IOOptionBits options)
{
    shutDown();
    return IOService::willTerminate(provider, options);
}

void ScufValorDriver::stop(IOService *provider)
{
    PMstop();
    shutDown();
    IOService::stop(provider);
}

void ScufValorDriver::free()
{
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    if (rumbleLock) {
        IOLockFree(rumbleLock);
        rumbleLock = nullptr;
    }
    IOService::free();
}
