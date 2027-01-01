// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>
//
//   app --> macOS mixer --> ring buffer --> USB transfers --> headphones
//   app <-- macOS       <-- ring buffer <-- USB transfers <-- microphone
//
// The headphones are fed, with silence if need be, for as long as the headset
// is there. The microphone is only read while an app records.

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/audio/IOAudioDefines.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/usb/IOUSBHostPipe.h>

#include "Gip.h"
#include "ScufValorAudio.h"

#define LOG(fmt, ...) IOLog("ScufValorDriver: audio: " fmt "\n", ##__VA_ARGS__)

// A packet holds 1 ms of sound
static const uint32_t kTransferPackets = 8;                     // as in xone
static const uint32_t kTransferCount = 3;
static const uint32_t kRingTransfers = 32;
static const uint32_t kSafetyMs = 2;                            // late completions

static const uint32_t kStartDelay = 10;                         // USB frames, 1 ms each
static const uint32_t kMinDelay = 2;

static const SInt32 kVolumeMax = 80;                            // steps of 0.5 dB
static const SInt32 kVolumeInitial = 50;                        // -15 dB, to protect ears
static const IOFixed kVolumeMinDb = -40 * 65536;
static const uint32_t kUnity = 65536;
static const uint32_t kHalfDecibel = 61870;                     // 10^(-0.5/20) * kUnity

static constexpr uint32_t gainFor(SInt32 level)
{
    uint32_t gain = level > 0 ? kUnity : 0;
    for (SInt32 step = level; step < kVolumeMax; step++) {
        gain = static_cast<uint32_t>(static_cast<uint64_t>(gain) * kHalfDecibel / kUnity);
    }
    return gain;
}
static_assert(gainFor(0) == 0 && gainFor(kVolumeMax) == kUnity, "wrong volume limits");
static_assert(gainFor(40) > 6520 && gainFor(40) < 6560, "40 steps must be -20 dB");

struct StreamFormat {
    const char *name;
    IOAudioStreamDirection direction;
    uint32_t packetFrames;      // also the sample rate in kHz
    uint32_t channels;
    uint32_t packetSize;        // on USB
};

static const StreamFormat kSpeakers = {
    "SCUF Valor Headset", kIOAudioStreamDirectionOutput, 48, 2,
    kGipSamplesHeaderSize + kGipSamplesSize
};
static const StreamFormat kMicrophone = {
    "SCUF Valor Microphone", kIOAudioStreamDirectionInput, 24, 1, 64
};

// ---- What both directions share ---------------------------------------------

struct Transfer {
    IOBufferMemoryDescriptor *buffer;
    uint8_t *bytes;
    IOUSBHostIsochronousTransaction packets[kTransferPackets];
    IOUSBHostIsochronousTransactionCompletion completion;
};

class ScufValorStream : public IOAudioEngine {
    OSDeclareAbstractStructors(ScufValorStream)

public:
    bool initHardware(IOService *provider) override;
    void free() override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override;
    IOReturn performFormatChange(IOAudioStream *stream, const IOAudioStreamFormat *format,
                                 const IOAudioSampleRate *rate) override;

    IOReturn startTransfers();
    void stopTransfers();
    void close();

protected:
    const StreamFormat *format;
    Transfer transfers[kTransferCount];
    int16_t *samples;           // the ring buffer
    uint32_t ringFrames;
    uint32_t dropouts;          // since macOS started the stream

    IOLock *lock;               // the two fields below
    bool active;                // macOS is playing or recording
    UInt32 position;            // next frame of the ring

    bool open(const StreamFormat *streamFormat, IOUSBHostInterface *usbInterface, uint8_t endpoint);

    // Moves the samples of one transfer. `time` is when it ended on USB.
    virtual void process(Transfer *transfer, AbsoluteTime time) = 0;

private:
    IOLock *usbLock;            // never taken in a completion
    IOUSBHostInterface *interface;
    IOUSBHostPipe *pipe;
    IOBufferMemoryDescriptor *ring;
    uint64_t nextFrame;         // USB frame of the next transfer
    volatile bool running;

    IOReturn submit(Transfer *transfer);
    void stopTransfersLocked();
    static void transferDone(void *owner, void *parameter, IOReturn status,
                             IOUSBHostIsochronousTransaction *packets);
};

OSDefineMetaClassAndAbstractStructors(ScufValorStream, IOAudioEngine)

// Allocates everything, so that nothing is allocated while playing
bool ScufValorStream::open(const StreamFormat *streamFormat, IOUSBHostInterface *usbInterface,
                           uint8_t endpoint)
{
    if (!init(nullptr)) {
        return false;
    }
    format = streamFormat;
    ringFrames = format->packetFrames * kTransferPackets * kRingTransfers;
    const uint32_t ringSize = ringFrames * format->channels * sizeof(int16_t);

    lock = IOLockAlloc();
    usbLock = IOLockAlloc();
    ring = IOBufferMemoryDescriptor::withCapacity(ringSize, kIODirectionInOut);
    if (!lock || !usbLock || !ring) {
        return false;
    }
    samples = static_cast<int16_t *>(ring->getBytesNoCopy());
    bzero(samples, ringSize);

    usbInterface->retain();
    interface = usbInterface;
    pipe = interface->copyPipe(endpoint);
    if (!pipe) {
        LOG("no pipe for endpoint 0x%02x", endpoint);
        return false;
    }

    const bool isInput = format->direction == kIOAudioStreamDirectionInput;
    for (Transfer &transfer : transfers) {
        transfer.buffer = interface->createIOBuffer(isInput ? kIODirectionIn : kIODirectionOut,
                                                    kTransferPackets * format->packetSize);
        if (!transfer.buffer) {
            return false;
        }
        transfer.bytes = static_cast<uint8_t *>(transfer.buffer->getBytesNoCopy());

        for (uint32_t i = 0; i < kTransferPackets; i++) {
            transfer.packets[i].requestCount = format->packetSize;
            transfer.packets[i].offset = i * format->packetSize;
        }
        transfer.completion.owner = this;
        transfer.completion.action = &ScufValorStream::transferDone;
        transfer.completion.parameter = &transfer;
    }
    return true;
}

bool ScufValorStream::initHardware(IOService *provider)
{
    if (!IOAudioEngine::initHardware(provider)) {
        return false;
    }
    const IOAudioSampleRate rate = { format->packetFrames * 1000, 0 };
    setDescription(format->name);
    setSampleRate(&rate);
    setNumSampleFramesPerBuffer(ringFrames);
    setSampleOffset((kTransferPackets + kSafetyMs) * format->packetFrames);

    IOAudioStreamFormat pcm = {};
    pcm.fNumChannels = format->channels;
    pcm.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
    pcm.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    pcm.fBitDepth = 16;
    pcm.fBitWidth = 16;
    pcm.fAlignment = kIOAudioStreamAlignmentHighByte;
    pcm.fByteOrder = kIOAudioStreamByteOrderLittleEndian;
    pcm.fIsMixable = true;

    IOAudioStream *stream = OSTypeAlloc(IOAudioStream);
    if (!stream) {
        return false;
    }
    bool ok = stream->initWithAudioEngine(this, format->direction, 1);
    if (ok) {
        stream->setSampleBuffer(samples, static_cast<UInt32>(ring->getLength()));
        stream->addAvailableFormat(&pcm, &rate, &rate);
        ok = stream->setFormat(&pcm) == kIOReturnSuccess &&
             addAudioStream(stream) == kIOReturnSuccess;
    }
    stream->release();
    return ok;
}

void ScufValorStream::free()
{
    close();
    OSSafeReleaseNULL(ring);
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    if (usbLock) {
        IOLockFree(usbLock);
        usbLock = nullptr;
    }
    IOAudioEngine::free();
}

IOReturn ScufValorStream::performAudioEngineStart()
{
    IOLockLock(lock);
    position = 0;
    dropouts = 0;
    active = true;
    takeTimeStamp(false);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn ScufValorStream::performAudioEngineStop()
{
    IOLockLock(lock);
    active = false;
    IOLockUnlock(lock);
    setProperty("Dropouts", dropouts, 32);
    return kIOReturnSuccess;
}

// macOS erases what was played up to here, so it must already be copied
UInt32 ScufValorStream::getCurrentSampleFrame()
{
    IOLockLock(lock);
    const UInt32 result = position;
    IOLockUnlock(lock);
    return result;
}

// There is only one format and one rate
IOReturn ScufValorStream::performFormatChange(IOAudioStream *, const IOAudioStreamFormat *,
                                              const IOAudioSampleRate *)
{
    return kIOReturnSuccess;
}

IOReturn ScufValorStream::startTransfers()
{
    IOReturn result = kIOReturnNotReady;    // the headset is gone

    IOLockLock(usbLock);
    if (pipe) {
        nextFrame = interface->getFrameNumber() + kStartDelay;
        running = true;
        for (Transfer &transfer : transfers) {
            result = submit(&transfer);
            if (result != kIOReturnSuccess) {
                stopTransfersLocked();
                break;
            }
        }
    }
    IOLockUnlock(usbLock);
    return result;
}

void ScufValorStream::stopTransfers()
{
    IOLockLock(usbLock);
    stopTransfersLocked();
    IOLockUnlock(usbLock);
}

void ScufValorStream::stopTransfersLocked()
{
    running = false;
    if (!pipe) {
        return;
    }
    const IOReturn result = pipe->abort(IOUSBHostIOSource::kAbortSynchronous);
    if (result != kIOReturnSuccess) {
        LOG("abort: 0x%08x", result);
    }
}

// Safe to call more than once. macOS can still start the stream afterwards, and
// then gets an error.
void ScufValorStream::close()
{
    if (!usbLock) {
        return;
    }
    IOLockLock(usbLock);
    stopTransfersLocked();
    OSSafeReleaseNULL(pipe);
    OSSafeReleaseNULL(interface);
    for (Transfer &transfer : transfers) {
        OSSafeReleaseNULL(transfer.buffer);
    }
    IOLockUnlock(usbLock);
}

IOReturn ScufValorStream::submit(Transfer *transfer)
{
    // After a delay, skip the frames that are already gone
    const uint64_t now = interface->getFrameNumber();
    if (nextFrame < now + kMinDelay) {
        nextFrame = now + kStartDelay;
        dropouts++;
    }

    const IOReturn result = pipe->io(transfer->buffer, transfer->packets, kTransferPackets,
                                     nextFrame, kIsochronousTransferOptionsNone,
                                     &transfer->completion);
    if (result != kIOReturnSuccess) {
        LOG("could not queue a transfer: 0x%08x", result);
        return result;
    }
    nextFrame += kTransferPackets;
    return kIOReturnSuccess;
}

void ScufValorStream::transferDone(void *owner, void *parameter, IOReturn status,
                                   IOUSBHostIsochronousTransaction *packets)
{
    ScufValorStream *self = static_cast<ScufValorStream *>(owner);
    if (!self->running || status == kIOReturnAborted) {
        return;
    }
    Transfer *transfer = static_cast<Transfer *>(parameter);
    AbsoluteTime time = packets[kTransferPackets - 1].timeStamp;
    if (time == 0) {
        clock_get_uptime(&time);
    }
    self->process(transfer, time);
    self->submit(transfer);
}

// ---- Headphones -------------------------------------------------------------

class ScufValorSpeakers : public ScufValorStream {
    OSDeclareDefaultStructors(ScufValorSpeakers)

public:
    bool open(IOUSBHostInterface *usbInterface, uint8_t endpoint, uint8_t headset);
    bool initHardware(IOService *provider) override;
    IOReturn performAudioEngineStart() override;
    IOReturn clipOutputSamples(const void *mixBuffer, void *sampleBuffer, UInt32 firstFrame,
                               UInt32 frameCount, const IOAudioStreamFormat *pcm,
                               IOAudioStream *stream) override;

protected:
    void process(Transfer *transfer, AbsoluteTime time) override;

private:
    uint8_t sequence;
    bool firstLoop;
    volatile uint32_t gain;     // kUnity is full volume

    static IOReturn volumeChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue,
                                  SInt32 newValue);
};

OSDefineMetaClassAndStructors(ScufValorSpeakers, ScufValorStream)

bool ScufValorSpeakers::open(IOUSBHostInterface *usbInterface, uint8_t endpoint, uint8_t headset)
{
    if (!ScufValorStream::open(&kSpeakers, usbInterface, endpoint)) {
        return false;
    }
    for (Transfer &transfer : transfers) {
        bzero(transfer.bytes, kTransferPackets * kSpeakers.packetSize);
        for (uint32_t i = 0; i < kTransferPackets; i++) {
            sequence++;
            gipWriteSamplesHeader(transfer.bytes + i * kSpeakers.packetSize, headset, sequence);
        }
    }
    return true;
}

bool ScufValorSpeakers::initHardware(IOService *provider)
{
    if (!ScufValorStream::initHardware(provider)) {
        return false;
    }
    const uint32_t queuedMs = kTransferPackets * kTransferCount;
    setOutputSampleLatency(queuedMs * kSpeakers.packetFrames);
    setProperty("DelayMs", kTransferPackets + kSafetyMs + queuedMs, 32);

    gain = gainFor(kVolumeInitial);
    IOAudioLevelControl *control = IOAudioLevelControl::createVolumeControl(
        kVolumeInitial, 0, kVolumeMax, kVolumeMinDb, 0, kIOAudioControlChannelIDAll,
        kIOAudioControlChannelNameAll, 0, kIOAudioControlUsageOutput);
    if (!control) {
        return false;
    }
    control->setValueChangeHandler(&ScufValorSpeakers::volumeChanged, this);
    const bool ok = addDefaultAudioControl(control) == kIOReturnSuccess;
    control->release();
    return ok;
}

IOReturn ScufValorSpeakers::volumeChanged(OSObject *target, IOAudioControl *, SInt32, SInt32 newValue)
{
    static_cast<ScufValorSpeakers *>(target)->gain = gainFor(newValue);
    return kIOReturnSuccess;
}

IOReturn ScufValorSpeakers::performAudioEngineStart()
{
    IOLockLock(lock);
    firstLoop = true;
    IOLockUnlock(lock);
    return ScufValorStream::performAudioEngineStart();
}

IOReturn ScufValorSpeakers::clipOutputSamples(const void *mixBuffer, void *sampleBuffer,
                                              UInt32 firstFrame, UInt32 frameCount,
                                              const IOAudioStreamFormat *, IOAudioStream *)
{
    const float *in = static_cast<const float *>(mixBuffer) + firstFrame * kSpeakers.channels;
    int16_t *out = static_cast<int16_t *>(sampleBuffer) + firstFrame * kSpeakers.channels;

    const float scale = static_cast<float>(gain) * (32767.0f / kUnity);

    for (UInt32 i = 0; i < frameCount * kSpeakers.channels; i++) {
        float sample = in[i] * scale;
        if (sample > 32767.0f) {
            sample = 32767.0f;
        } else if (sample < -32767.0f) {
            sample = -32767.0f;
        }
        out[i] = static_cast<int16_t>(sample);
    }
    return kIOReturnSuccess;
}

// The end of the previous transfer is the playback position that macOS sees.
// The transfers still queued are the declared latency.
void ScufValorSpeakers::process(Transfer *transfer, AbsoluteTime time)
{
    uint8_t *packet = transfer->bytes;

    IOLockLock(lock);
    if (active && position == 0) {
        if (!firstLoop) {
            takeTimeStamp(true, &time);
        }
        firstLoop = false;
    }

    for (uint32_t i = 0; i < kTransferPackets; i++, packet += kSpeakers.packetSize) {
        if (++sequence == 0) {
            sequence = 1;
        }
        packet[kGipSequenceOffset] = sequence;

        if (active) {
            memcpy(packet + kGipSamplesHeaderSize, samples + position * kSpeakers.channels,
                   kGipSamplesSize);
            position += kSpeakers.packetFrames;
        } else {
            bzero(packet + kGipSamplesHeaderSize, kGipSamplesSize);
        }
    }
    if (position >= ringFrames) {
        position = 0;
    }
    IOLockUnlock(lock);
}

// ---- Microphone -------------------------------------------------------------

class ScufValorMicrophone : public ScufValorStream {
    OSDeclareDefaultStructors(ScufValorMicrophone)

public:
    bool open(IOUSBHostInterface *usbInterface, uint8_t endpoint);
    bool initHardware(IOService *provider) override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    IOReturn convertInputSamples(const void *sampleBuffer, void *destination, UInt32 firstFrame,
                                 UInt32 frameCount, const IOAudioStreamFormat *pcm,
                                 IOAudioStream *stream) override;

protected:
    void process(Transfer *transfer, AbsoluteTime time) override;
};

OSDefineMetaClassAndStructors(ScufValorMicrophone, ScufValorStream)

bool ScufValorMicrophone::open(IOUSBHostInterface *usbInterface, uint8_t endpoint)
{
    return ScufValorStream::open(&kMicrophone, usbInterface, endpoint);
}

bool ScufValorMicrophone::initHardware(IOService *provider)
{
    setProperty("DelayMs", kTransferPackets + kSafetyMs, 32);
    return ScufValorStream::initHardware(provider);
}

IOReturn ScufValorMicrophone::performAudioEngineStart()
{
    const IOReturn result = startTransfers();
    if (result != kIOReturnSuccess) {
        return result;
    }
    IOSleep(kStartDelay);   // macOS must count from the first packet
    return ScufValorStream::performAudioEngineStart();
}

IOReturn ScufValorMicrophone::performAudioEngineStop()
{
    stopTransfers();
    return ScufValorStream::performAudioEngineStop();
}

IOReturn ScufValorMicrophone::convertInputSamples(const void *sampleBuffer, void *destination,
                                                  UInt32 firstFrame, UInt32 frameCount,
                                                  const IOAudioStreamFormat *, IOAudioStream *)
{
    const int16_t *in = static_cast<const int16_t *>(sampleBuffer) + firstFrame;
    float *out = static_cast<float *>(destination);

    for (UInt32 i = 0; i < frameCount; i++) {
        out[i] = static_cast<float>(in[i]) * (1.0f / 32768.0f);
    }
    return kIOReturnSuccess;
}

// Every packet fills 1 ms of the ring. Silence replaces what did not arrive, so
// that a muted microphone does not stall the app that records.
void ScufValorMicrophone::process(Transfer *transfer, AbsoluteTime time)
{
    const uint32_t wanted = kMicrophone.packetFrames * sizeof(int16_t);
    const uint8_t *packet = transfer->bytes;

    IOLockLock(lock);
    for (uint32_t i = 0; i < kTransferPackets; i++, packet += kMicrophone.packetSize) {
        uint8_t *out = reinterpret_cast<uint8_t *>(samples + position);
        uint32_t length;
        const uint8_t *in = gipReadSamples(packet, transfer->packets[i].completeCount, length);

        if (length < wanted) {
            bzero(out + length, wanted - length);
            dropouts++;
        } else {
            length = wanted;
        }
        if (in) {
            memcpy(out, in, length);
        }
        position += kMicrophone.packetFrames;
    }
    if (position >= ringFrames) {
        position = 0;
        takeTimeStamp(true, &time);
    }
    IOLockUnlock(lock);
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
    return true;
}

void ScufValorAudio::free()
{
    OSSafeReleaseNULL(speakers);
    OSSafeReleaseNULL(microphone);
    IOAudioDevice::free();
}

bool ScufValorAudio::addSpeakers(IOUSBHostInterface *interface, uint8_t endpoint, uint8_t headset)
{
    speakers = OSTypeAlloc(ScufValorSpeakers);
    return speakers && speakers->open(interface, endpoint, headset) &&
           activateAudioEngine(speakers) == kIOReturnSuccess &&
           speakers->startTransfers() == kIOReturnSuccess;
}

bool ScufValorAudio::addMicrophone(IOUSBHostInterface *interface, uint8_t endpoint)
{
    microphone = OSTypeAlloc(ScufValorMicrophone);
    return microphone && microphone->open(interface, endpoint) &&
           activateAudioEngine(microphone) == kIOReturnSuccess;
}

void ScufValorAudio::closeStreams()
{
    if (speakers) {
        speakers->close();
    }
    if (microphone) {
        microphone->close();
    }
}
