// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include "..\IsoCompletionQueue.h"
#include "..\IsoPacketCursor.h"

class TransferObject
{
};

namespace
{
using Queue = IsoCompletionQueue<32>;
TransferObject slots[32];

void Check(bool condition, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "USB ring test failed at line %d\n", line);
        std::exit(1);
    }
}
#define CHECK(condition) Check((condition), __LINE__)

void ReorderedCompletions()
{
    Queue queue;
    Queue::Completion item{};
    Queue::Interval period{};
    CHECK(queue.Take(8, 0, item, period) == Queue::Result::Empty);

    // Slot 2 returned after three later transfers. The next cycle must still
    // follow the original USB submission order, not the order of the callbacks.
    const ULONG order[] = {0, 1, 3, 4, 5, 2, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7};
    ULONG submitted = 0;
    ULONGLONG lastTime = 0;
    for (ULONG i = 0; i < ARRAYSIZE(order); ++i)
    {
        const ULONG slot = order[i];
        if (!queue.Queue(slot, {&slots[slot], 100 + i, 1000 + i * 10}))
        {
            CHECK(submitted == 2);
            continue;
        }
        ULONG processed = 0;
        while (queue.Take(8, processed, item, period) == Queue::Result::Ready)
        {
            CHECK(item.Transfer == &slots[submitted % 8]);
            CHECK(item.TimeUs >= lastTime && item.Qpc == item.TimeUs * 10);
            CHECK(period.TimeUs == (lastTime ? item.TimeUs - lastTime : 0));
            CHECK(period.Qpc == period.TimeUs * 10);
            lastTime = item.TimeUs;
            ++submitted;
            ++processed;
        }
    }
    CHECK(submitted == ARRAYSIZE(order));
}

void EarlyAndInlineCompletions(ULONG depth)
{
    Queue queue;
    Queue::Completion item{};
    Queue::Interval period{};
    for (ULONG i = 0; i < depth; ++i)
    {
        CHECK(!queue.Queue(i, {&slots[i], 1, 1}));
    }
    for (ULONG i = 0; i < depth; ++i)
    {
        CHECK(queue.Take(depth, i, item, period) == Queue::Result::Ready);
        CHECK(item.Transfer == &slots[i]);
        CHECK(!queue.Queue(i, {&slots[i], 2, 2}));
    }
    CHECK(queue.Take(depth, depth, item, period) == Queue::Result::Defer);
    for (ULONG i = 0; i < depth; ++i)
    {
        CHECK(queue.Take(depth, i, item, period) == Queue::Result::Ready);
        CHECK(item.Transfer == &slots[i] && item.Qpc == 2);
    }
    CHECK(queue.Take(depth, depth, item, period) == Queue::Result::Empty);
    CHECK(queue.Queue(0, {&slots[0], 3, 3}));
}

void CaptureDuringResubmission()
{
    // Four full-speed packets, or eight high-speed packets in a slot
    // shared by three requests. Every MDL must stay inside its own part.
    const ULONG capacities[] = {32 * 1024, (32 * 8 * 3072 / 3) & ~4095UL};
    const ULONG transfers[] = {4 * 1023, 8 * 3072};
    for (ULONG i = 0; i < ARRAYSIZE(capacities); ++i)
    {
        const ULONG stride = IsoCaptureBuffers::Stride(capacities[i], 4096, transfers[i]);
        CHECK(stride >= transfers[i] && stride % 4096 == 0);
        CHECK((IsoCaptureBuffers::Count - 1) * stride + transfers[i] <= capacities[i]);
    }
    CHECK(!IsoCaptureBuffers::Stride(3 * 4096 - 1, 4096, 4096));
    CHECK(!IsoCaptureBuffers::Stride(3 * 4096, 4096, 0x100000001ULL));

    IsoCaptureBuffers buffers;
    ULONG             samples[IsoCaptureBuffers::Count]{};
    CHECK(!buffers.SelectForMixer(1));

    ULONG last = buffers.WriteIndex();
    samples[last] = 1;
    const auto first = buffers.Publish({100, 0, 48});
    CHECK(!first.EndQpc && !first.Bytes);
    for (LONGLONG wake = 1; wake <= 12; ++wake)
    {
        // The next transfer may start writing before the mixer selects the
        // previous completion. A stalled reader must also survive later laps.
        const ULONG selected = last;
        const ULONG value = samples[selected];
        samples[buffers.WriteIndex()] = value + 1;
        CHECK(buffers.SelectForMixer(wake) && samples[selected] == value);
        const auto & time = buffers.MixerTime();
        CHECK(time.EndQpc == value * 100);
        CHECK(buffers.SelectForMixer(wake));
        for (ULONG i = 1; i <= 8; ++i)
        {
            last = buffers.WriteIndex();
            samples[last] = value + i;
            const auto retired = buffers.Publish({(value + i) * 100, 100, 48 + i});
            CHECK(!buffers.SelectForMixer(wake));
            CHECK(buffers.WriteIndex() != last && buffers.WriteIndex() != selected);
            CHECK(samples[selected] == value);
            CHECK(retired.EndQpc == (value + i - 1) * 100);
            CHECK(time.EndQpc == value * 100);
            CHECK(time.Bytes == (wake == 1 ? 48UL : 56UL));
        }
    }
}

void CaptureTimestamps()
{
    // The RT packet starts and ends inside two completed USB transfers.
    const IsoCaptureTime start{11000, 1000, 384};
    const IsoCaptureTime end{21000, 1000, 376};
    CHECK(start.At(0) == 10000);
    CHECK(start.At(288 + 4 * 8) == 10833);
    CHECK(end.At(96) == 20255);
    CHECK(end.At(376) == 21000 && end.At(384) == 21000);
    CHECK((IsoCaptureTime{1000, 0, 384}.At(8) == 1000));
    CHECK((IsoCaptureTime{1000, 1250, 384}.At(8) == 1000));
    CHECK((IsoCaptureTime{1000, 250, 0}.At(0) == 1000));
    CHECK((IsoCaptureTime{1ULL << 63, 1ULL << 63, 4}.At(3) == 3ULL << 61));
}

void WindowsStartupLead()
{
    // Windows starts with only 24 free microframes. When the first
    // eight IN packets arrive, four more OUT packets aren't enough.
    const LONGLONG primed = IsoPacketCursor::WindowsOutputTarget(0, 8, 4, 12);
    const LONGLONG next = IsoPacketCursor::WindowsOutputTarget(8, 8, 4, 12);
    CHECK(primed == 24);
    CHECK(next - 24 == 8); // One transfer left at the next OUT completion.
    CHECK(IsoPacketCursor::WindowsOutputTarget(0, 8, 8, 12) == 28);
    CHECK(IsoPacketCursor::WindowsOutputTarget(0, 8, 2, 12) == 8);
    CHECK(IsoPacketCursor::WindowsOutputTarget(6, 3, 4, 2) == 14);
}

void WindowsDuplexCatchUp()
{
    // Use all of a newly completed 1 ms transfer. After four completions
    // at once, both directions can catch up in two wakes without losing lead.
    LONGLONG input = IsoPacketCursor::WindowsInputTarget(16, 8, 8, 4);
    CHECK(input == 16);
    LONGLONG output = input + 24;
    input = IsoPacketCursor::WindowsInputTarget(48, input, 8, 4);
    output += 24;
    CHECK(input == 40 && output - input == 24);
    input = IsoPacketCursor::WindowsInputTarget(48, input, 8, 4);
    output += 8;
    CHECK(input == 48 && output - input == 24);
    CHECK(IsoPacketCursor::WindowsInputTarget(48, 40 + 2, 4, 2) == 46);
}

void PartialPacketAtDeadline()
{
    IsoPacketCursor cursor{};
    LONGLONG processed = 8;
    cursor.Bytes = 42 * 8;
    CHECK(!cursor.Expire(8, 42 * 8, processed));
    CHECK(cursor.Take(6 * 8, 8) == 8);
    CHECK(cursor.Take(5 * 8, 8) == 8);
    CHECK(cursor.Offset == 2 * 8);
    CHECK(cursor.NextPacket(processed) == 7);
    CHECK(cursor.Expire(8, 48 * 8, processed));
    CHECK(cursor.Offset == 0);
    CHECK(cursor.TakeMissing(0, 8, 6) == 0);
    CHECK(cursor.TakeMissing(3, 8, 6) == 3 * 8);
    CHECK(!cursor.Expire(8, 48 * 8, processed));
    CHECK(cursor.TakeMissing(32, 8, 6) == 8);
    CHECK(cursor.MissingBytes == 0);
}

void OutputInFlight()
{
    IsoPacketCursor cursor{};
    LONGLONG processed = 80;
    CHECK(!cursor.PastOutputDeadline(processed, 80, 8, 125, 0, 300));
    CHECK(!cursor.PastOutputDeadline(processed, 80, 8, 125, 1000, 900));
    CHECK(!cursor.PastOutputDeadline(processed, 80, 8, 125, 1000, 1125));
    CHECK(cursor.PastOutputDeadline(processed, 80, 8, 125, 1000, 1126));
    CHECK(!cursor.PastOutputDeadline(processed, 80, 8, 125, 1000, 2000));
    CHECK(!cursor.PastOutputDeadline(processed, 88, 8, 125, 1000, 1500));
    CHECK(!cursor.PastOutputDeadline(processed, 72, 8, 125, 1000, 1500));

    // Finish one packet, then leave part of the next for another callback.
    CHECK(cursor.Take(48, 64) == 48);
    CHECK(cursor.Take(48, 16) == 16);
    processed += 2;
    CHECK(!cursor.PastOutputDeadline(processed, 80, 8, 125, 1000, 1250));
    CHECK(cursor.PastOutputDeadline(processed, 80, 8, 125, 1000, 1251));
    CHECK(!cursor.PastOutputDeadline(processed, 80, 4, 250, 1000, 1251));
    CHECK(cursor.PastOutputDeadline(processed, 80, 4, 250, 1000, 1501));
    CHECK(cursor.Expire(88, 8 * 48, processed));
    CHECK(cursor.MissingBytes == 8 * 48 - 64);
}

void RecycledPacketLengths()
{
    // Four eight-packet transfers. A six-frame packet on one lap can
    // contain only five frames on the next. Use the original byte count.
    IsoPacketCursor cursor{};
    LONGLONG processed = 0;
    CHECK(!cursor.Expire(32 - 32, 0, processed));
    CHECK(cursor.Expire(40 - 32, 47 * 8, processed));
    CHECK(processed == 8);
    CHECK(cursor.TakeMissing(32, 8, 6) == 6 * 8);
    CHECK(cursor.Expire(112 - 32, (47 + 9 * 48) * 8, processed));
    CHECK(processed == 80);
    ULONG frames = 6;
    while (cursor.MissingBytes)
    {
        const ULONG bytes = cursor.TakeMissing(32, 8, 6);
        CHECK(bytes && bytes <= 6 * 8 && bytes % 8 == 0);
        frames += bytes / 8;
    }
    CHECK(frames == 479 && cursor.Bytes == 479 * 8);
    CHECK(cursor.TakeMissing(32, 8, 6) == 0);
}

void CatchUpAtFractionalRate()
{
    // A 10 ms pause at 44.1 kHz spans more than two four-transfer rings.
    IsoPacketCursor cursor{};
    LONGLONG processed = 0;
    for (ULONG i = 1; i <= 10; ++i)
    {
        CHECK(cursor.Expire(i * 8, i * 441 / 10 * 6, processed));
        CHECK(!cursor.HasTransferInHand(processed, i * 8, 8));
    }
    CHECK(cursor.MissingBytes == 441 * 6);
    while (cursor.MissingBytes)
    {
        CHECK(cursor.TakeMissing(32, 6, 6) != 0);
    }
    CHECK(!cursor.HasTransferInHand(82, 80, 8));
    CHECK(cursor.Take(5 * 6, 2 * 6) == 2 * 6);
    CHECK(!cursor.HasTransferInHand(88, 80, 8));
    CHECK(cursor.Take(3 * 6, 32 * 6) == 3 * 6);
    CHECK(cursor.HasTransferInHand(88, 80, 8));

    // Retiring empty packets advances the slot, but loses no audio.
    CHECK(!cursor.Expire(88, cursor.Bytes, processed));
    CHECK(processed == 88);
    CHECK(cursor.Expire(96, cursor.Bytes + 44 * 6, processed));
}
}

int main()
{
    ReorderedCompletions();
    for (ULONG depth = 1; depth <= ARRAYSIZE(slots); ++depth)
    {
        EarlyAndInlineCompletions(depth);
    }
    CaptureDuringResubmission();
    CaptureTimestamps();
    WindowsStartupLead();
    WindowsDuplexCatchUp();
    PartialPacketAtDeadline();
    OutputInFlight();
    RecycledPacketLengths();
    CatchUpAtFractionalRate();
}
