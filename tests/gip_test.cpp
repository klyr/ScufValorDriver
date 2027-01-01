// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>

#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "../src/Gip.h"

static void testHeader()
{
    GipHeader h;

    const uint8_t simple[] = { 0x03, 0x21, 0x07, 0x02, 0x80, 0x00 };
    assert(gipReadHeader(simple, sizeof(simple), h));
    assert(h.command == kGipStatus && (h.options & kGipSenderMask) == 1 && h.sequence == 7);
    assert(h.length == 2 && h.offset == 0 && h.size == 4);

    // First chunk: 2 bytes here (length padded to 2 bytes), 300 in total
    const uint8_t chunk[] = { 0x04, 0xf1, 0x01, 0x82, 0x00, 0xac, 0x02, 0xaa, 0xbb };
    assert(gipReadHeader(chunk, sizeof(chunk), h));
    assert(h.length == 2 && h.offset == 300 && h.size == 7);

    assert(!gipReadHeader(simple, 3, h));                   // no length
    assert(!gipReadHeader(simple, sizeof(simple) - 1, h));  // payload cut short
    assert(!gipReadHeader(chunk, 6, h));                    // offset cut short

    const uint8_t endless[] = { 0x04, 0x21, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    assert(!gipReadHeader(endless, sizeof(endless), h));
}

static void testAudioFormats()
{
    uint8_t count;
    uint8_t identity[16 + 16 + 5] = {};
    identity[20] = 16;                      // formats follow the offset table
    identity[32] = 2;
    identity[33] = 0x05;
    identity[34] = 0x10;
    identity[35] = 0x09;
    identity[36] = 0x10;

    const uint8_t *formats = gipAudioFormats(identity, sizeof(identity), count);
    assert(formats == identity + 33 && count == 2);

    assert(!gipAudioFormats(identity, sizeof(identity) - 1, count) && count == 0);
    assert(!gipAudioFormats(identity, 32, count));          // offset at the end
    assert(!gipAudioFormats(identity, 21, count));          // no offset table

    identity[21] = 0xff;                                    // offset out of bounds
    assert(!gipAudioFormats(identity, sizeof(identity), count));

    identity[20] = identity[21] = 0;                        // not an audio device
    assert(!gipAudioFormats(identity, sizeof(identity), count));
}

// From a SCUF Valor with a headset plugged in
static void testRealHeadset()
{
    const uint8_t packet[] = {
        0x04, 0xf1, 0x02, 0xba, 0x00, 0x6a, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x6a, 0x00, 0x59, 0x00, 0x16, 0x00, 0x1b, 0x00, 0x1e, 0x00, 0x25, 0x00,
        0x2b, 0x00, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x05,
        0x00, 0x01, 0x09, 0x10, 0x06, 0x01, 0x02, 0x03, 0x04, 0x08, 0x60, 0x05, 0x01, 0x04, 0x05, 0x08
    };
    GipHeader h;
    assert(gipReadHeader(packet, sizeof(packet), h));
    assert(h.command == kGipIdentify && h.length == 58 && h.offset == 106 && h.size == 6);

    uint8_t count;
    const uint8_t *formats = gipAudioFormats(packet + h.size, h.length, count);
    assert(formats && count == 1 && formats[0] == 0x09 && formats[1] == kGipStereo48k);
}

static void testSamplesHeader()
{
    uint8_t packet[kGipSamplesHeaderSize + kGipSamplesSize] = {};
    gipWriteSamplesHeader(packet, 1, 42);

    GipHeader h;
    assert(gipReadHeader(packet, sizeof(packet), h));
    assert(h.command == kGipSamples && h.options == 0x21 && h.sequence == 42);
    assert(h.length == kGipSamplesSize && h.size == kGipSamplesHeaderSize);
}

// Copies a packet over old sound, and checks that `samples` bytes are followed
// by silence, with nothing written past the end
static bool copiesSamples(const uint8_t *packet, uint32_t size, uint32_t samples)
{
    const uint32_t wanted = 48;     // 1 ms of kGipMono24k
    uint8_t out[wanted + 1];
    memset(out, 0xee, sizeof(out));

    assert(gipCopySamples(packet, size, out, wanted) == (samples == wanted));
    for (uint32_t i = 0; i < wanted; i++) {
        if (out[i] != (i < samples ? 0xaa : 0)) {
            return false;
        }
    }
    return out[wanted] == 0xee;
}

static void testCopySamples()
{
    uint8_t packet[64];
    memset(packet, 0xaa, sizeof(packet));
    packet[0] = kGipSamples;
    packet[1] = 0x21;
    packet[2] = 0x01;
    packet[3] = 50;

    assert(copiesSamples(packet, 54, 48));
    assert(copiesSamples(packet, 53, 0));   // cut short
    assert(copiesSamples(packet, 0, 0));    // nothing received

    packet[3] = 60;                         // more than 1 ms
    assert(copiesSamples(packet, 64, 48));
    packet[3] = 22;                         // less than 1 ms
    assert(copiesSamples(packet, 26, 20));
    packet[3] = 2;                          // no samples
    assert(copiesSamples(packet, 6, 0));

    packet[0] = kGipStatus;
    packet[3] = 50;
    assert(copiesSamples(packet, 54, 0));
}

int main()
{
    testHeader();
    testAudioFormats();
    testRealHeadset();
    testSamplesHeader();
    testCopySamples();
    puts("ok");
}
