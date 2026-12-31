// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>
//
//   macOS mixer --> ring buffer --> USB transfers --> headset
//      clipOutputSamples()     fill()
//
// The stream runs, with silence if need be, for as long as the headset is
// there. macOS only starts and stops the copy from the ring buffer.

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/audio/IOAudioDefines.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioStream.h>

#include "Gip.h"
#include "ScufValorAudio.h"

#define LOG(fmt, ...) IOLog("ScufValorDriver: audio: " fmt "\n", ##__VA_ARGS__)

static const uint32_t kSampleRate = 48000;
static const uint32_t kChannels = 2;
static const uint32_t kFrameSize = kChannels * sizeof(int16_t);
static const uint32_t kPacketFrames = kGipSamplesSize / kFrameSize;     // 1 ms
static const uint32_t kPacketSize = kGipSamplesHeaderSize + kGipSamplesSize;

static const uint32_t kTransferPackets = 4;
static const uint32_t kTransferFrames = kTransferPackets * kPacketFrames;
static const uint32_t kTransferCount = 6;                       // 24 ms queued ahead
static const uint32_t kRingFrames = kTransferFrames * 64;       // a whole number of transfers
static const uint32_t kSafetyFrames = 2 * kPacketFrames;        // late completions
static const uint64_t kStartDelay = 10;                         // USB frames, 1 ms each
static const uint64_t kMinDelay = 2;

static const SInt32 kVolumeMax = 80;                            // steps of 0.5 dB
static const SInt32 kVolumeInitial = 50;                        // -15 dB, to protect ears
static const IOFixed kVolumeMinDb = -40 * 65536;
static const float kHalfDecibel = 0.944061f;

struct Transfer {
    IOBufferMemoryDescriptor *buffer;
    IOUSBHostIsochronousTransaction packets[kTransferPackets];
};

class ScufValorAudioEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(ScufValorAudioEngine)

public:
    bool initHardware(IOService *provider) override;
    void free() override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override;
    IOReturn performFormatChange(IOAudioStream *stream, const IOAudioStreamFormat *format,
                                 const IOAudioSampleRate *rate) override;
    IOReturn clipOutputSamples(const void *mixBuffer, void *sampleBuffer, UInt32 firstFrame,
                               UInt32 frameCount, const IOAudioStreamFormat *format,
                               IOAudioStream *stream) override;

    bool startStream(IOUSBHostInterface *usbInterface, IOUSBHostPipe *usbPipe, uint8_t gipReceiver);
    void stopStream();

private:
    IOUSBHostInterface *interface;
    IOUSBHostPipe *pipe;
    IOBufferMemoryDescriptor *ring;
    Transfer transfers[kTransferCount];
    uint64_t nextFrame;         // USB frame of the next transfer
    uint8_t receiver;
    uint8_t sequence;
    volatile bool streaming;

    IOLock *lock;               // the three fields below
    bool playing;
    bool firstLoop;
    UInt32 position;            // next frame to copy from the ring
    volatile SInt32 volume;

    bool addStream();
    bool addVolume();
    void fill(Transfer *transfer, AbsoluteTime time);
    bool submit(Transfer *transfer);
    static void transferDone(void *owner, void *parameter, IOReturn status,
                             IOUSBHostIsochronousTransaction *packets);
    static IOReturn volumeChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue,
                                  SInt32 newValue);
};

OSDefineMetaClassAndStructors(ScufValorAudioEngine, IOAudioEngine)

bool ScufValorAudioEngine::initHardware(IOService *provider)
{
    if (!IOAudioEngine::initHardware(provider)) {
        return false;
    }
    lock = IOLockAlloc();
    ring = IOBufferMemoryDescriptor::withCapacity(kRingFrames * kFrameSize, kIODirectionOut);
    if (!lock || !ring) {
        return false;
    }
    bzero(ring->getBytesNoCopy(), kRingFrames * kFrameSize);

    const IOAudioSampleRate rate = { kSampleRate, 0 };
    setDescription("SCUF Valor Headset");
    setSampleRate(&rate);
    setNumSampleFramesPerBuffer(kRingFrames);
    setSampleOffset(kTransferFrames + kSafetyFrames);
    setOutputSampleLatency(kTransferFrames * kTransferCount);

    return addStream() && addVolume();
}

bool ScufValorAudioEngine::addStream()
{
    const IOAudioSampleRate rate = { kSampleRate, 0 };
    IOAudioStreamFormat format = {};
    format.fNumChannels = kChannels;
    format.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
    format.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    format.fBitDepth = 16;
    format.fBitWidth = 16;
    format.fAlignment = kIOAudioStreamAlignmentHighByte;
    format.fByteOrder = kIOAudioStreamByteOrderLittleEndian;
    format.fIsMixable = true;

    IOAudioStream *stream = OSTypeAlloc(IOAudioStream);
    if (!stream) {
        return false;
    }
    bool ok = stream->initWithAudioEngine(this, kIOAudioStreamDirectionOutput, 1);
    if (ok) {
        stream->setSampleBuffer(ring->getBytesNoCopy(), kRingFrames * kFrameSize);
        stream->addAvailableFormat(&format, &rate, &rate);
        ok = stream->setFormat(&format) == kIOReturnSuccess &&
             addAudioStream(stream) == kIOReturnSuccess;
    }
    stream->release();
    return ok;
}

bool ScufValorAudioEngine::addVolume()
{
    volume = kVolumeInitial;
    IOAudioLevelControl *control = IOAudioLevelControl::createVolumeControl(
        kVolumeInitial, 0, kVolumeMax, kVolumeMinDb, 0, kIOAudioControlChannelIDAll,
        kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageOutput);
    if (!control) {
        return false;
    }
    control->setValueChangeHandler(&ScufValorAudioEngine::volumeChanged, this);
    const bool ok = addDefaultAudioControl(control) == kIOReturnSuccess;
    control->release();
    return ok;
}

IOReturn ScufValorAudioEngine::volumeChanged(OSObject *target, IOAudioControl *, SInt32,
                                             SInt32 newValue)
{
    static_cast<ScufValorAudioEngine *>(target)->volume = newValue;
    return kIOReturnSuccess;
}

void ScufValorAudioEngine::free()
{
    stopStream();
    OSSafeReleaseNULL(ring);
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    IOAudioEngine::free();
}

IOReturn ScufValorAudioEngine::performAudioEngineStart()
{
    IOLockLock(lock);
    position = 0;
    firstLoop = true;
    playing = true;
    takeTimeStamp(false);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn ScufValorAudioEngine::performAudioEngineStop()
{
    IOLockLock(lock);
    playing = false;
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

// macOS erases the ring up to here, so it must already be copied
UInt32 ScufValorAudioEngine::getCurrentSampleFrame()
{
    IOLockLock(lock);
    const UInt32 result = position;
    IOLockUnlock(lock);
    return result;
}

// There is only one format and one rate
IOReturn ScufValorAudioEngine::performFormatChange(IOAudioStream *, const IOAudioStreamFormat *,
                                                   const IOAudioSampleRate *)
{
    return kIOReturnSuccess;
}

IOReturn ScufValorAudioEngine::clipOutputSamples(const void *mixBuffer, void *sampleBuffer,
                                                 UInt32 firstFrame, UInt32 frameCount,
                                                 const IOAudioStreamFormat *, IOAudioStream *)
{
    const float *in = static_cast<const float *>(mixBuffer) + firstFrame * kChannels;
    int16_t *out = static_cast<int16_t *>(sampleBuffer) + firstFrame * kChannels;

    const SInt32 level = volume;
    float gain = level > 0 ? 1.0f : 0.0f;
    for (SInt32 step = level; step < kVolumeMax; step++) {
        gain *= kHalfDecibel;
    }

    for (UInt32 i = 0; i < frameCount * kChannels; i++) {
        float sample = in[i] * gain;
        if (sample > 1.0f) {
            sample = 1.0f;
        } else if (sample < -1.0f) {
            sample = -1.0f;
        }
        out[i] = static_cast<int16_t>(sample * 32767.0f);
    }
    return kIOReturnSuccess;
}

// ---- USB stream -------------------------------------------------------------

bool ScufValorAudioEngine::startStream(IOUSBHostInterface *usbInterface, IOUSBHostPipe *usbPipe,
                                       uint8_t gipReceiver)
{
    usbInterface->retain();
    usbPipe->retain();
    interface = usbInterface;
    pipe = usbPipe;
    receiver = gipReceiver;

    for (Transfer &transfer : transfers) {
        transfer.buffer = interface->createIOBuffer(kIODirectionOut, kTransferPackets * kPacketSize);
        if (!transfer.buffer) {
            stopStream();
            return false;
        }
    }

    nextFrame = interface->getFrameNumber() + kStartDelay;
    streaming = true;
    for (Transfer &transfer : transfers) {
        fill(&transfer, 0);
        if (!submit(&transfer)) {
            stopStream();
            return false;
        }
    }
    return true;
}

// Safe to call more than once
void ScufValorAudioEngine::stopStream()
{
    streaming = false;
    if (pipe) {
        const IOReturn result = pipe->abort(IOUSBHostIOSource::kAbortSynchronous);
        if (result != kIOReturnSuccess) {
            LOG("abort: 0x%08x", result);
        }
    }
    OSSafeReleaseNULL(pipe);
    OSSafeReleaseNULL(interface);
    for (Transfer &transfer : transfers) {
        OSSafeReleaseNULL(transfer.buffer);
    }
}

// `time` is when the previous transfer ended: the moment macOS sees as the
// playback position. The transfers still queued are the declared latency.
void ScufValorAudioEngine::fill(Transfer *transfer, AbsoluteTime time)
{
    uint8_t *packet = static_cast<uint8_t *>(transfer->buffer->getBytesNoCopy());
    const uint8_t *samples = static_cast<const uint8_t *>(ring->getBytesNoCopy());

    IOLockLock(lock);
    if (playing && position == 0) {
        if (!firstLoop) {
            takeTimeStamp(true, &time);
        }
        firstLoop = false;
    }

    for (uint32_t i = 0; i < kTransferPackets; i++, packet += kPacketSize) {
        if (++sequence == 0) {
            sequence = 1;
        }
        gipWriteSamplesHeader(packet, receiver, sequence);

        if (playing) {
            memcpy(packet + kGipSamplesHeaderSize, samples + position * kFrameSize, kGipSamplesSize);
            position += kPacketFrames;
        } else {
            bzero(packet + kGipSamplesHeaderSize, kGipSamplesSize);
        }
    }
    if (position >= kRingFrames) {
        position = 0;
    }
    IOLockUnlock(lock);
}

bool ScufValorAudioEngine::submit(Transfer *transfer)
{
    for (uint32_t i = 0; i < kTransferPackets; i++) {
        transfer->packets[i] = {};
        transfer->packets[i].status = kIOReturnInvalid;
        transfer->packets[i].requestCount = kPacketSize;
        transfer->packets[i].offset = i * kPacketSize;
    }

    IOUSBHostIsochronousTransactionCompletion completion = {};
    completion.owner = this;
    completion.action = &ScufValorAudioEngine::transferDone;
    completion.parameter = transfer;

    // After a delay, skip the frames that are already gone
    const uint64_t now = interface->getFrameNumber();
    if (nextFrame < now + kMinDelay) {
        nextFrame = now + kStartDelay;
    }

    const IOReturn result = pipe->io(transfer->buffer, transfer->packets, kTransferPackets,
                                     nextFrame, kIsochronousTransferOptionsNone, &completion);
    if (result != kIOReturnSuccess) {
        LOG("could not queue a transfer: 0x%08x", result);
        return false;
    }
    nextFrame += kTransferPackets;
    return true;
}

void ScufValorAudioEngine::transferDone(void *owner, void *parameter, IOReturn status,
                                        IOUSBHostIsochronousTransaction *packets)
{
    ScufValorAudioEngine *self = static_cast<ScufValorAudioEngine *>(owner);
    if (!self->streaming || status == kIOReturnAborted) {
        return;
    }
    Transfer *transfer = static_cast<Transfer *>(parameter);
    AbsoluteTime time = packets[kTransferPackets - 1].timeStamp;
    if (time == 0) {
        clock_get_uptime(&time);
    }
    self->fill(transfer, time);
    self->submit(transfer);
}

// ---- Device -----------------------------------------------------------------

OSDefineMetaClassAndStructors(ScufValorAudio, IOAudioDevice)

bool ScufValorAudio::initHardware(IOService *provider)
{
    if (!IOAudioDevice::initHardware(provider)) {
        return false;
    }
    setFamilyManagePower(false);    // the driver removes this device before sleep
    setDeviceName("SCUF Valor Headset");
    setDeviceShortName("SCUF Valor");
    setManufacturerName("SCUF Gaming");
    setDeviceTransportType(kIOAudioDeviceTransportTypeUSB);

    engine = OSTypeAlloc(ScufValorAudioEngine);
    return engine && engine->init(nullptr) && activateAudioEngine(engine) == kIOReturnSuccess;
}

void ScufValorAudio::free()
{
    OSSafeReleaseNULL(engine);
    IOAudioDevice::free();
}

bool ScufValorAudio::startStream(IOUSBHostInterface *interface, IOUSBHostPipe *pipe, uint8_t receiver)
{
    return engine->startStream(interface, pipe, receiver);
}

void ScufValorAudio::stopStream()
{
    engine->stopStream();
}
