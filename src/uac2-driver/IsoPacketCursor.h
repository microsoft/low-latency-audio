// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License

#pragma once

// The IN completion marks the end of the transfer, not its start.
struct IsoCaptureTime
{
    ULONGLONG EndQpc;
    ULONGLONG PeriodQpc;
    ULONG     Bytes;

    ULONGLONG At(ULONG offset) const
    {
        if ((offset >= Bytes) || (PeriodQpc > EndQpc))
        {
            return EndQpc;
        }
        // Split the product so even a long completion gap can't overflow.
        return EndQpc - PeriodQpc + (PeriodQpc / Bytes) * offset + (PeriodQpc % Bytes) * offset / Bytes;
    }
};

// One IN transfer slot. The controller can start filling it again before
// the next completion. Keep the last completion and the mixer's current
// selection separate from the next USB write, even if the mixer stalls.
// The transfer's spin lock protects publication and selection.
class IsoCaptureBuffers
{
  public:
    static constexpr ULONG Count = 3;

    static ULONG Stride(ULONG capacity, ULONG pageSize, ULONGLONG transferBytes)
    {
        const ULONG stride = (capacity / Count) & ~(pageSize - 1);
        return (transferBytes <= stride) ? stride : 0;
    }

    ULONG WriteIndex() const
    {
        return m_write;
    }

    IsoCaptureTime Publish(IsoCaptureTime time)
    {
        const auto retired = m_latestTime;
        m_latestTime = time;
        m_latest = m_write;
        m_write = (m_write + 1) % Count;
        if (m_write == m_reader)
        {
            m_write = (m_write + 1) % Count;
        }
        return retired;
    }

    bool SelectForMixer(LONGLONG wake)
    {
        if (m_latest == Count)
        {
            return false;
        }
        // The single mixer finishes all its copies before the next wake.
        // Never replace a selection halfway through building a packet list.
        if (m_readerWake != wake)
        {
            m_readerWake = wake;
            m_reader = m_latest;
            m_readerTime = m_latestTime;
        }
        return m_reader == m_latest;
    }

    const IsoCaptureTime & MixerTime() const
    {
        return m_readerTime;
    }

  private:
    ULONG          m_write{0};
    ULONG          m_latest{Count};
    ULONG          m_reader{Count};
    LONGLONG       m_readerWake{-1};
    IsoCaptureTime m_latestTime{};
    IsoCaptureTime m_readerTime{};
};

// Mixer-side position in one USB pipe. Packet lengths can change on every
// trip around the ring. Never count a recycled slot toward an older packet.
struct IsoPacketCursor
{
    LONGLONG Bytes{0};
    LONGLONG MissingBytes{0};
    ULONG    Offset{0};

    LONGLONG NextPacket(LONGLONG processed) const
    {
        // The packet counter includes a packet with an unfinished tail.
        return processed - (Offset ? 1 : 0);
    }

    static LONGLONG WindowsInputTarget(LONGLONG completed, LONGLONG processedWithOffset, ULONG packetsPerIrp, ULONG depth)
    {
        // OUT can fill at most depth - 1 transfers per wake. Advancing IN
        // farther after a stall would permanently reduce the playback lead.
        const LONGLONG limit = processedWithOffset + (depth - 1) * packetsPerIrp;
        return completed < limit ? completed : limit;
    }

    static LONGLONG WindowsOutputTarget(LONGLONG inputFrame, ULONG framesPerIrp, ULONG depth, ULONG offsetFrames)
    {
        // Capture may advance while the initial fill waits for room. Keep
        // the lead relative to capture and leave one transfer for USB.
        const ULONG requested = 2 * framesPerIrp + offsetFrames;
        const ULONG limit = (depth - 1) * framesPerIrp;
        return inputFrame + (requested < limit ? requested : limit);
    }

    ULONG Take(ULONG availableBytes, LONGLONG creditBytes)
    {
        if (creditBytes <= 0)
        {
            return 0;
        }
        const ULONG bytes = creditBytes < availableBytes ? (ULONG)creditBytes : availableBytes;
        Offset = bytes < availableBytes ? Offset + bytes : 0;
        Bytes += bytes;
        return bytes;
    }

    bool Expire(LONGLONG firstAvailable, LONGLONG expiredBytes, LONGLONG & processed)
    {
        if (NextPacket(processed) >= firstAvailable)
        {
            return false;
        }
        processed = firstAvailable;
        Offset = 0;
        const LONGLONG missing = expiredBytes - Bytes;
        Bytes = expiredBytes;
        if (missing <= 0)
        {
            return false;
        }
        MissingBytes += missing;
        return true;
    }

    // A small lead while catching up can disappear at the very next completion.
    bool HasTransferInHand(LONGLONG processed, LONGLONG firstAvailable, ULONG packetsPerIrp) const
    {
        return (MissingBytes == 0) && (NextPacket(processed) >= firstAvailable + packetsPerIrp);
    }

    // The controller can consume part of OUT before completing the transfer.
    // Estimate only within the next transfer, allowing the entire packet interval.
    // Only Expire can retire packets or change the byte count.
    bool PastOutputDeadline(LONGLONG processed, LONGLONG completed, ULONG packetsPerIrp, ULONG packetUs, ULONGLONG completedUs, ULONGLONG nowUs) const
    {
        const LONGLONG lead = NextPacket(processed) - completed;
        if ((lead < 0) || (lead >= packetsPerIrp) || !completedUs || (nowUs <= completedUs))
        {
            return false;
        }
        const ULONGLONG elapsedUs = nowUs - completedUs;
        return (elapsedUs > (ULONGLONG)(lead + 1) * packetUs) && (elapsedUs < (ULONGLONG)packetsPerIrp * packetUs);
    }

    // Consume the gap only as the host releases buffers, even if several
    // rings expired while it was in a callback.
    ULONG TakeMissing(LONGLONG creditFrames, ULONG bytesPerFrame, ULONG maxFrames)
    {
        if ((MissingBytes == 0) || (creditFrames <= 0))
        {
            return 0;
        }
        const ULONG frames = creditFrames < maxFrames ? (ULONG)creditFrames : maxFrames;
        const ULONG limit = frames * bytesPerFrame;
        const ULONG bytes = MissingBytes < limit ? (ULONG)MissingBytes : limit;
        MissingBytes -= bytes;
        return bytes;
    }
};
