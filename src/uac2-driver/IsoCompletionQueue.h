// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License

#pragma once

class TransferObject;

// One queue per pipe, protected by the stream's packet spin lock. The stream owns
// the transfers and their URBs. No WDF request or completion parameters are kept.
template <ULONG Capacity>
class IsoCompletionQueue
{
  public:
    struct Completion
    {
        TransferObject * Transfer;
        ULONGLONG        TimeUs;
        ULONGLONG        Qpc;
    };

    struct Interval
    {
        ULONGLONG TimeUs;
        ULONGLONG Qpc;
    };

    enum class Result
    {
        Empty,
        Ready,
        Defer
    };

    ULONG NextIndex() const
    {
        return m_next;
    }

    ULONGLONG LastTimeUs() const
    {
        return m_lastTimeUs;
    }

    // Only the caller that acquires the queue may process and resubmit transfers.
    bool Queue(ULONG index, Completion completion)
    {
        m_slots[index] = completion;
        if (m_draining || (index != m_next))
        {
            return false;
        }
        m_draining = true;
        return true;
    }

    Result Take(ULONG depth, ULONG processed, Completion & completion, Interval & period)
    {
        if (m_slots[m_next].Transfer == nullptr)
        {
            m_draining = false;
            return Result::Empty;
        }
        if (processed == depth)
        {
            // Keep ownership across the handoff to the mixer. A send can complete inline.
            return Result::Defer;
        }
        completion = m_slots[m_next];
        m_slots[m_next] = {};
        m_next = (m_next + 1) % depth;

        // Callbacks can observe the clock in the opposite order to the transfers.
        // Don't let an older sample wrap or move the next interval's origin back.
        if (completion.TimeUs < m_lastTimeUs)
        {
            completion.TimeUs = m_lastTimeUs;
        }
        if (completion.Qpc < m_lastQpc)
        {
            completion.Qpc = m_lastQpc;
        }
        period.TimeUs = m_lastTimeUs ? completion.TimeUs - m_lastTimeUs : 0;
        period.Qpc = m_lastQpc ? completion.Qpc - m_lastQpc : 0;
        m_lastTimeUs = completion.TimeUs;
        m_lastQpc = completion.Qpc;
        return Result::Ready;
    }

  private:
    Completion m_slots[Capacity]{};
    ULONGLONG  m_lastTimeUs{0};
    ULONGLONG  m_lastQpc{0};
    ULONG      m_next{0};
    bool       m_draining{true}; // StartIsoStream owns the queue until all initial sends are done.
};
