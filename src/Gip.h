// SPDX-License-Identifier: GPL-2.0-or-later
//
// Packet parsing for the Xbox controller protocol (GIP), free of kernel
// dependencies so that tests/gip_test.cpp can run it.
//
// Adapted from xone (https://github.com/medusalix/xone)
//   Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>

#pragma once

#include <stdint.h>
#include <string.h>

enum GipCommand : uint8_t {
    kGipAcknowledge = 0x01,
    kGipAnnounce    = 0x02,
    kGipStatus      = 0x03,
    kGipIdentify    = 0x04,
    kGipPower       = 0x05,
    kGipAudio       = 0x08,
    kGipSamples     = 0x60,
};

// First payload byte of kGipAudio
enum GipAudioCommand : uint8_t {
    kGipAudioFormat = 0x02,
    kGipAudioVolume = 0x03,
};

// Low 4 bits of the options are the sender: 0 = controller, others = accessories
enum GipOption : uint8_t {
    kGipSenderMask = 0x0f,
    kGipNeedsAck   = 0x10,
    kGipInternal   = 0x20,
    kGipChunkStart = 0x40,
    kGipChunk      = 0x80,
};

static const uint8_t kGipConnected = 0x80;  // in the first status byte

// Audio formats, 16-bit
static const uint8_t kGipMono24k = 0x09;
static const uint8_t kGipStereo48k = 0x10;

// One millisecond of kGipStereo48k
static const uint32_t kGipSamplesSize = 192;
static const uint32_t kGipSamplesHeaderSize = 6;
static const uint32_t kGipSequenceOffset = 2;

struct GipHeader {
    uint8_t command;
    uint8_t options;
    uint8_t sequence;
    uint32_t length;        // payload bytes in this packet
    uint32_t offset;        // chunks only; the total length in the first chunk
    uint32_t size;          // header bytes
};

// 7 bits per byte, low bits first, bit 7 set when more bytes follow
static inline bool gipReadVarint(const uint8_t *data, uint32_t size, uint32_t &position,
                                 uint32_t &value)
{
    value = 0;

    for (uint32_t shift = 0; shift < 28 && position < size; shift += 7) {
        const uint8_t byte = data[position++];
        value |= static_cast<uint32_t>(byte & 0x7f) << shift;

        if (!(byte & 0x80)) {
            return true;
        }
    }
    return false;
}

// False if the header or its payload does not fit in the packet
static inline bool gipReadHeader(const uint8_t *data, uint32_t size, GipHeader &header)
{
    if (size < 4) {
        return false;
    }
    header = {};
    header.command = data[0];
    header.options = data[1];
    header.sequence = data[2];
    header.size = 3;

    if (!gipReadVarint(data, size, header.size, header.length)) {
        return false;
    }
    if ((header.options & kGipChunk) &&
        !gipReadVarint(data, size, header.size, header.offset)) {
        return false;
    }
    return header.length <= size - header.size;
}

// Finds the audio formats in an identify payload: `count` pairs of bytes,
// microphone format then headphone format. Null if there are none.
static inline const uint8_t *gipAudioFormats(const uint8_t *data, uint32_t size, uint8_t &count)
{
    const uint32_t base = 16;               // offsets are relative to this
    const uint32_t formatsField = base + 4;
    count = 0;

    if (size < formatsField + 2) {
        return nullptr;
    }
    const uint32_t offset = data[formatsField] | (static_cast<uint32_t>(data[formatsField + 1]) << 8);
    const uint32_t start = base + offset;
    if (offset == 0 || start >= size) {
        return nullptr;
    }

    const uint8_t pairs = data[start];
    if (pairs == 0 || pairs * 2u > size - start - 1) {
        return nullptr;
    }
    count = pairs;
    return data + start + 1;
}

// Copies the samples of a microphone packet, which follow a 2-byte flow rate.
// Always fills `out`, with silence if need be. False if samples were missing.
static inline bool gipCopySamples(const uint8_t *data, uint32_t size, uint8_t *out, uint32_t wanted)
{
    const uint32_t flowRateSize = 2;
    GipHeader header;
    uint32_t length = 0;

    if (gipReadHeader(data, size, header) && header.command == kGipSamples &&
        header.length > flowRateSize) {
        length = header.length - flowRateSize;
        length = length < wanted ? length : wanted;
        memcpy(out, data + header.size + flowRateSize, length);
    }
    memset(out + length, 0, wanted - length);
    return length == wanted;
}

// The length takes 2 bytes, padded to 3 because headers have an even size
static inline void gipWriteSamplesHeader(uint8_t *packet, uint8_t receiver, uint8_t sequence)
{
    packet[0] = kGipSamples;
    packet[1] = static_cast<uint8_t>(kGipInternal | receiver);
    packet[kGipSequenceOffset] = sequence;
    packet[3] = (kGipSamplesSize & 0x7f) | 0x80;
    packet[4] = (kGipSamplesSize >> 7) | 0x80;
    packet[5] = 0x00;
}
