// Copyright (c) Yamaha Corporation.
// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License
// ============================================================================
// This is part of the Microsoft Low-Latency Audio driver project.
// Further information: https://aka.ms/asio
// ============================================================================
// ASIO is a trademark and software of Steinberg Media Technologies GmbH

/*++

Module Name:

    StreamObject.cpp

Abstract:

    Implement a class to manage USB streaming.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "Device.h"
#include "Public.h"
#include "Common.h"
#include "USBAudio.h"
#include "USBAudioConfiguration.h"
#include "StreamObject.h"
#include "StreamEngine.h"
#include "ErrorStatistics.h"
#include "TransferObject.h"
#include "RtPacketObject.h"
#include "AsioBufferObject.h"
#include "AudioIsochronousEngine.h"

#ifndef __INTELLISENSE__
#include "StreamObject.tmh"
#endif

_Use_decl_annotations_
PAGED_CODE_SEG
StreamObject * StreamObject::Create(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine,
    const StreamStatuses     ioStable,
    const StreamStatuses     ioStreaming,
    const StreamStatuses     ioSteady,
    const ULONG              maxIrpNumber
)
{
    PAGED_CODE();

    // The transfer object arrays hold UAC_MAX_QUEUED_IRP_NUMBER IRPs.
    if ((maxIrpNumber == 0) || (maxIrpNumber > UAC_MAX_QUEUED_IRP_NUMBER))
    {
        return nullptr;
    }

    StreamObject * streamObject = new (POOL_FLAG_NON_PAGED, DRIVER_TAG) StreamObject(deviceContext, audioIsochronousEngine, ioStable, ioStreaming, ioSteady, maxIrpNumber);

    if ((streamObject != nullptr) && ((streamObject->m_positionSpinLock == nullptr) || (streamObject->m_packetSpinLock == nullptr)))
    {
        delete streamObject;
        streamObject = nullptr;
    }

    return streamObject;
}

_Use_decl_annotations_
PAGED_CODE_SEG
StreamObject::StreamObject(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine,
    const StreamStatuses     ioStable,
    const StreamStatuses     ioStreaming,
    const StreamStatuses     ioSteady,
    const ULONG              maxIrpNumber
)
    : m_deviceContext(deviceContext), m_audioIsochronousEngine(audioIsochronousEngine), c_ioStable(ioStable), c_ioStreaming(ioStreaming), c_ioSteady(ioSteady), c_maxIrpNumber(maxIrpNumber)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS              status;

    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    AddRef();

    KeInitializeEvent(&m_noPendingRequestEvent, NotificationEvent, FALSE);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = deviceContext->Device;
    status = WdfSpinLockCreate(&attributes, &m_positionSpinLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfSpinLockCreate failed %!STATUS!", status);
        m_positionSpinLock = nullptr;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = deviceContext->Device;
    status = WdfSpinLockCreate(&attributes, &m_packetSpinLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfSpinLockCreate failed %!STATUS!", status);
        m_packetSpinLock = nullptr;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
StreamObject::~StreamObject()
{
    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    //
    // In cases where WaitForPendingRequests() is never called, m_pendingRequests will have a value of 1; therefore, this state is determined using m_pendingRequestsRundown.
    //
    ASSERT(InterlockedCompareExchange(&m_pendingRequests, 0, 0) == ((m_pendingRequestsRundown == TRUE) ? 0 : 1));

    // The thread is stopped before cancellation, but a completion can still
    // signal its wake event until the last request has run down.
    delete m_mixingEngineThread;

    for (ULONG index = 0; index < ARRAYSIZE(m_inputTransferObject); index++)
    {
        if (m_inputTransferObject[index] != nullptr)
        {
            m_inputTransferObject[index]->Release();
            m_inputTransferObject[index] = nullptr;
        }
        if (m_outputTransferObject[index] != nullptr)
        {
            m_outputTransferObject[index]->Release();
            m_outputTransferObject[index] = nullptr;
        }

        if (m_transferObjectFeedback[index] != nullptr)
        {
            m_transferObjectFeedback[index]->Release();
            m_transferObjectFeedback[index] = nullptr;
        }
    }

    if (m_packetSpinLock != nullptr)
    {
        WdfObjectDelete(m_packetSpinLock);
        m_packetSpinLock = nullptr;
    }

    if (m_positionSpinLock != nullptr)
    {
        WdfObjectDelete(m_positionSpinLock);
        m_positionSpinLock = nullptr;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

NONPAGED_CODE_SEG
_Use_decl_annotations_
LONG StreamObject::AddRef()
{
    return InterlockedIncrement(&m_referenceCounter);
}

NONPAGED_CODE_SEG
_Use_decl_annotations_
LONG StreamObject::Release()
{
    LONG counter = InterlockedDecrement(&m_referenceCounter);
    if (counter == 0)
    {
        delete this;
    }
    return counter;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::IncrementPendingRequests()
{
    LONG pendingRequests = InterlockedIncrement(&m_pendingRequests);
    ASSERT(pendingRequests > 1);
    UNREFERENCED_PARAMETER(pendingRequests);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::DecrementPendingRequests()
{
    LONG pendingRequests = InterlockedDecrement(&m_pendingRequests);
    ASSERT(pendingRequests >= 0);

    if (pendingRequests == 0)
    {
        KeSetEvent(&m_noPendingRequestEvent, IO_NO_INCREMENT, FALSE);
    }
}

PAGED_CODE_SEG
_Use_decl_annotations_
NTSTATUS StreamObject::WaitForPendingRequests()
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, pending requests %ld", InterlockedCompareExchange(&m_pendingRequests, 0, 0) - 1);

    //
    // While the following document specifies a timeout of 5 minutes, we will set it to 5 seconds—a more realistic duration for an audio driver.
    // https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/canceling-irps
    //
    LARGE_INTEGER timeout;
    timeout.QuadPart = -5000LL * 10000LL; // 5 seconds

    const LONG alreadyRundown = InterlockedCompareExchange(&m_pendingRequestsRundown, TRUE, FALSE);
    ASSERT(alreadyRundown == FALSE);
    if (alreadyRundown == FALSE)
    {
        DecrementPendingRequests();
    }
    if (KeWaitForSingleObject(&m_noPendingRequestEvent, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "%!FUNC! timeout occurred during the wait operation, pending requests %ld", InterlockedCompareExchange(&m_pendingRequests, 0, 0));
        status = STATUS_IO_TIMEOUT;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit %!STATUS!", status);

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::ResetNextMeasureFrames(
    LONG inputMeasureFrames,
    LONG outputMeasureFrames
)
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    m_inputProcessedFrames = 0;
    m_inputBytesLastOneSec = 0;
    m_outputProcessedFrames = 0;
    m_outputBytesLastOneSec = 0;

    m_inputNextMeasureFrames = inputMeasureFrames;
    m_outputNextMeasureFrames = outputMeasureFrames;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetStartIsoFrame(
    ULONG currentFrame,
    LONG  outputFrameDelay
)
{
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    WdfSpinLockAcquire(m_positionSpinLock);
    m_inputNextIsoFrame = m_outputNextIsoFrame = m_feedbackNextIsoFrame = m_startIsoFrame = currentFrame;

    if (outputFrameDelay >= 0)
    {
        m_outputNextIsoFrame += outputFrameDelay;
    }
    else
    {
        m_inputNextIsoFrame += (ULONG)(0 - outputFrameDelay);
    }

    WdfSpinLockRelease(m_positionSpinLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetIsoFrameDelay(
    ULONG firstPacketLatency
)
{
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    WdfSpinLockAcquire(m_positionSpinLock);
    m_inputIsoFrameDelay =
        m_outputIsoFrameDelay =
            m_feedbackIsoFrameDelay = firstPacketLatency;

    WdfSpinLockRelease(m_positionSpinLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::SetTransferObject(
    LONG             index,
    IsoDirection     direction,
    TransferObject * transferObject
)
{
    class TransferObject ** transferObjectArray = nullptr;

    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    ASSERT((ULONG)index < c_maxIrpNumber);

    switch (direction)
    {
    case IsoDirection::In:
        transferObjectArray = &(m_inputTransferObject[index]);
        break;
    case IsoDirection::Out:
        transferObjectArray = &(m_outputTransferObject[index]);
        break;
    case IsoDirection::Feedback:
        transferObjectArray = &(m_transferObjectFeedback[index]);
        break;
    default:
        ASSERT((direction == IsoDirection::In) || (direction == IsoDirection::Out) || (direction == IsoDirection::Feedback));
        break;
    }

    if (transferObject != nullptr)
    {
        ASSERT(transferObjectArray != nullptr);
        if (transferObjectArray != nullptr)
        {
            *transferObjectArray = transferObject;
        }
    }
    else
    {
        ASSERT(transferObjectArray != nullptr);
        if (transferObjectArray != nullptr)
        {
            *transferObjectArray = nullptr;
        }
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
TransferObject *
StreamObject::GetTransferObject(
    LONG         index,
    IsoDirection direction
)
{
    TransferObject * transferObject = nullptr;

    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    ASSERT((ULONG)index < c_maxIrpNumber);

    switch (direction)
    {
    case IsoDirection::In:
        transferObject = m_inputTransferObject[index];
        break;
    case IsoDirection::Out:
        transferObject = m_outputTransferObject[index];
        break;
    case IsoDirection::Feedback:
        transferObject = m_transferObjectFeedback[index];
        break;
    default:
        ASSERT((direction == IsoDirection::In) || (direction == IsoDirection::Out) || (direction == IsoDirection::Feedback));
        break;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return transferObject;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG
StreamObject::GetStartFrame(
    IsoDirection direction,
    ULONG        numPackets
)
{
    ULONG startFrame = 0;
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    WdfSpinLockAcquire(m_positionSpinLock);

    switch (direction)
    {
    case IsoDirection::In: {
        startFrame = m_inputNextIsoFrame + m_inputIsoFrameDelay;
        // m_inputNextIsoFrame = startFrame + m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp;
        m_inputNextIsoFrame = startFrame + ((numPackets << (m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.Interval - 1)) / m_deviceContext->FramesPerMs);
        m_inputIsoFrameDelay = 0;
    }
    break;
    case IsoDirection::Out: {
        startFrame = m_outputNextIsoFrame + m_outputIsoFrameDelay;
        // m_outputNextIsoFrame = startFrame + m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp;
        m_outputNextIsoFrame = startFrame + ((numPackets << (m_audioIsochronousEngine->GetOutputInterfaceAndPipe().PipeInfo.Interval - 1)) / m_deviceContext->FramesPerMs);
        m_outputIsoFrameDelay = 0;
    }
    break;
    case IsoDirection::Feedback: {
        startFrame = m_feedbackNextIsoFrame + m_feedbackIsoFrameDelay;
        // m_feedbackNextIsoFrame = startFrame + m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp;
        m_feedbackNextIsoFrame = startFrame + ((numPackets << (m_audioIsochronousEngine->GetAudioStreamPropertySet().FeedbackProperty.FeedbackInterval - 1)) / m_deviceContext->FramesPerMs);
        m_feedbackIsoFrameDelay = 0;
    }
    break;
    default:
        ASSERT((direction == IsoDirection::In) || (direction == IsoDirection::Out));
        break;
    }

    WdfSpinLockRelease(m_positionSpinLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return startFrame;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
StreamObject::CancelRequestAll()
{
    NTSTATUS status = STATUS_SUCCESS;
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    for (ULONG index = 0; index < ARRAYSIZE(m_inputTransferObject); index++)
    {
        if (m_inputTransferObject[index] != nullptr)
        {
            m_inputTransferObject[index]->CancelRequest();
        }
        if (m_outputTransferObject[index] != nullptr)
        {
            m_outputTransferObject[index]->CancelRequest();
        }
        if (m_transferObjectFeedback[index] != nullptr)
        {
            m_transferObjectFeedback[index]->CancelRequest();
        }
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit %!STATUS!", status);
    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::QueueCompletion(
    TransferObject * transferObject,
    ULONGLONG        currentTimeUs,
    ULONGLONG        qpcPosition
)
{
    const IsoDirection direction = transferObject->GetDirection();
    const ULONG        index = (ULONG)transferObject->GetIndex();
    ASSERT(index < c_maxIrpNumber);
    ASSERT(toULONG(direction) < ARRAYSIZE(m_completions));

    WdfSpinLockAcquire(m_packetSpinLock);
    TrackCompletionProcessor();
    auto &      queue = m_completions[toInt(direction)];
    const ULONG expected = queue.NextIndex();
    const bool  drain = queue.Queue(index, {transferObject, currentTimeUs, qpcPosition});
    WdfSpinLockRelease(m_packetSpinLock);

    if (index != expected)
    {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Holding %s completion at index %u for index %u", GetDirectionString(direction), index, expected);
    }
    return drain;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
TransferObject * StreamObject::TakeCompletion(
    IsoDirection direction,
    ULONG        processed
)
{
    CompletionQueue::Completion completion{};
    CompletionQueue::Interval   period{};
    WdfSpinLockAcquire(m_packetSpinLock);
    const auto result = m_completions[toInt(direction)].Take(c_maxIrpNumber, processed, completion, period);
    WdfSpinLockRelease(m_packetSpinLock);
    if (result != CompletionQueue::Result::Ready)
    {
        if (result == CompletionQueue::Result::Defer)
        {
            InterlockedOr(&m_deferredCompletions, 1L << toInt(direction));
        }
        return nullptr;
    }

    const ULONG thresholdUs = CompletionWarningThresholdUs();
    if (period.TimeUs > thresholdUs)
    {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "%s completion gap %llu us, threshold %u us", GetDirectionString(direction), period.TimeUs, thresholdUs);
        m_deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::CompletionGap, (ULONG)min(period.TimeUs, MAXULONG));
    }
    completion.Transfer->SetCompletionTime(completion.Qpc, period.Qpc);
    return completion.Transfer;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::ReportAudioLoss()
{
    if (IsIoSteady())
    {
        InterlockedExchange(&m_overloadDetected, TRUE);
    }
}

//
// Publishes the processor that runs the USB completions once several completions in a row
// have run on it, so that the mixing engine thread does not move back and forth when
// completions are spread over several processors.
//
_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::TrackCompletionProcessor()
{
    const LONG c_stableCompletionCount = 8;
    const LONG processor = (LONG)KeGetCurrentProcessorNumberEx(nullptr);

    if (m_completionProcessorCandidate != processor)
    {
        m_completionProcessorCandidate = processor;
        m_completionProcessorCount = 1;
    }
    else if ((m_completionProcessorCount < c_stableCompletionCount) && (++m_completionProcessorCount == c_stableCompletionCount))
    {
        InterlockedExchange(&m_completionProcessor, processor);
    }
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::CalculateSampleRate(
    const bool       input,
    const ULONG      bytesPerBlock,
    const ULONG      packetsPerSec,
    const ULONG      length,
    volatile ULONG & measuredSampleRate
)
{
    volatile LONG * processedFrames = 0;
    volatile LONG * bytesLastOneSec = nullptr;
    LONG *          nextMeasureFrames = nullptr;
    bool            updated = false;

    if (input)
    {
        processedFrames = &m_inputProcessedFrames;
        bytesLastOneSec = &m_inputBytesLastOneSec;
        nextMeasureFrames = &m_inputNextMeasureFrames;
    }
    else
    {
        processedFrames = &m_outputProcessedFrames;
        bytesLastOneSec = &m_outputBytesLastOneSec;
        nextMeasureFrames = &m_outputNextMeasureFrames;
    }

    InterlockedIncrement(processedFrames);
    InterlockedExchangeAdd(bytesLastOneSec, (LONG)length);

    ASSERT(bytesPerBlock != 0);
    if (*processedFrames >= *nextMeasureFrames)
    {
        updated = true;
        InterlockedExchangeAdd(nextMeasureFrames, packetsPerSec);
        LONG bytesOneSec = InterlockedExchange(bytesLastOneSec, 0);
        measuredSampleRate = bytesOneSec / bytesPerBlock;
    }
    return updated;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG
StreamObject::CalculateTransferSizeAndSetURB(
    const LONG  index,
    PURB        urb,
    const ULONG startFrame,
    const ULONG numPackets,
    const ULONG maxTransferSize,
    const ULONG lockDelayCount,
    LONG *      asyncPacketsCount,
    LONG *      syncPacketsCount
)
{
    LONGLONG inPosition = m_inputWritePosition;
    LONGLONG readPosition = m_outputReadPosition;
    ULONG    transferSamples = 0;
    ULONG    transferSize = 0;
    LONGLONG requiredSamples = 0;

    // Use only the contents of the previous IRP
    ULONG irpIndex = (index == 0) ? c_maxIrpNumber - 1 : index - 1;

    requiredSamples = 0;

    if (m_transferObjectFeedback[irpIndex] != nullptr)
    {
        requiredSamples = m_transferObjectFeedback[irpIndex]->GetFeedbackSamples();
        if (requiredSamples != 0)
        {
            m_transferObjectFeedback[irpIndex]->SetFeedbackSamples(0);
        }
    }
    else if (m_inputTransferObject[irpIndex] != nullptr)
    {
        requiredSamples = m_inputTransferObject[irpIndex]->GetFeedbackSamples();
        if (requiredSamples != 0)
        {
            m_inputTransferObject[irpIndex]->SetFeedbackSamples(0);
        }
    }
    m_inputPrevWritePosition = inPosition;

    if ((m_audioIsochronousEngine->GetAudioStreamPropertySet().IsDeviceSynchronous) || ((m_streamStatus & toInt(c_ioStable)) != (ULONG)toInt(c_ioStable) && !m_feedbackStable) || (lockDelayCount != 0) || (requiredSamples < numPackets))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "preparing output packets by calculation (independent to input)...");
        transferSamples = 0;

        LONG  remainder = m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleRate % m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec;
        ULONG rounded = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.SamplesPerPacket * m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec;
        if (((m_streamStatus & toInt(c_ioStable)) == (ULONG)toInt(c_ioStable)) && (m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MeasuredSampleRate != 0) && (m_deviceContext->UsbAudioConfiguration->GetClockEntityCountForTerminal() == 1))
        {
            remainder = ((LONG)m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MeasuredSampleRate - (LONG)rounded) % (LONG)m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec;
        }
        for (ULONG i = 0; i < numPackets; ++i)
        {
            ULONG samples = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.SamplesPerPacket;
            m_outputRemainder += remainder;
            if (m_outputRemainder - (LONG)m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec >= 0)
            {
                ++samples;
                m_outputRemainder -= m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec;
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Frame %u Packet %u: adjusting sample +1, %u samples, measured %u Hz, remainder %d, sum %d.",startFrame,i,samples,m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.InMeasuredSampleRate,remainder,m_outputRemainder);
                if (m_compensateSamples < 0)
                {
                    ++m_compensateSamples;
                    --samples;
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Frame %u Packet %u: compensating sample -1, %u samples.", startFrame, i, samples);
                }
            }
            else if (m_outputRemainder + (LONG)m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec <= 0)
            {
                --samples;
                m_outputRemainder += m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec;
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Frame %u Packet %u: adjusting sample -1, %u samples, measured %u Hz, remainder %d, sum %d.",startFrame,i,samples,m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.InMeasuredSampleRate,remainder,m_outputRemainder);
            }
            else
            {
                if (m_compensateSamples > 0)
                {
                    --m_compensateSamples;
                    ++samples;
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Frame %u Packet %u: compensating sample +1, %u samples.", startFrame, i, samples);
                }
            }

            ULONG packetSize = samples * m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;
            if (transferSize + packetSize > maxTransferSize)
            {
                packetSize = 0;
            }
            urb->UrbIsochronousTransfer.IsoPacket[i].Offset = transferSize;
            urb->UrbIsochronousTransfer.IsoPacket[i].Length = packetSize;
            transferSize += packetSize;
            InterlockedIncrement(asyncPacketsCount);
        }
        if (m_audioIsochronousEngine->GetAudioStreamPropertySet().IsDeviceSynchronous && (m_streamStatus & toInt(c_ioStable)) == (ULONG)toInt(c_ioStable))
        {
            transferSamples = transferSize / m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;
            m_outputSyncPosition += transferSize;
        }
        if (!m_audioIsochronousEngine->GetAudioStreamPropertySet().IsDeviceSynchronous && ((m_streamStatus & toInt(c_ioStable)) == (ULONG)toInt(c_ioStable) || m_feedbackStable))
        {
            // In cases where the OUT DPC comes back before the IN DPC,
            // the number of samples is calculated based on the theoretical value and sent.
            transferSamples = transferSize / m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;

            if (m_feedbackStable && (m_transferObjectFeedback[index] != nullptr))
            {
                m_transferObjectFeedback[index]->SetPresendSamples(transferSamples);
            }
            else if ((m_streamStatus & toInt(c_ioStable)) == (ULONG)toInt(c_ioStable) && (lockDelayCount == 0) && (m_inputTransferObject[index] != nullptr))
            {
                m_inputTransferObject[index]->SetPresendSamples(transferSamples);
            }

            m_outputSyncPosition += transferSize;
        }
    }
    else
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "preparing output packets by feedback (input or feedback endpoint)...");

        ULONG remainSamples = static_cast<ULONG>(requiredSamples);
        if (m_compensateSamples != 0)
        {
            remainSamples = (ULONG)((LONG)remainSamples + m_compensateSamples);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "compensating %d samples ", m_compensateSamples);
            m_compensateSamples = 0;
        }

        ULONG limitSamplesPerPacket = min((m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.MaxSamplesPerPacket), (m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.SamplesPerPacket + 1));
        if (remainSamples > limitSamplesPerPacket * numPackets)
        {
            m_compensateSamples = remainSamples - (limitSamplesPerPacket * numPackets);
            // Packet size is limited so that packets larger than MaximumPacketSize are not sent.
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "transfer size (%d) exceeds limit (%d).", remainSamples, limitSamplesPerPacket * numPackets);
            remainSamples = limitSamplesPerPacket * numPackets;
        }
        transferSamples = remainSamples;
        ULONG framesPerPacket = remainSamples / numPackets;
        ULONG remainder = remainSamples % numPackets;
        ULONG remainderSum = numPackets - 1;
        for (ULONG i = 0; i < numPackets; ++i)
        {
            ULONG samples = framesPerPacket;
            remainderSum += remainder;
            if (remainderSum >= numPackets)
            {
                ++samples;
                remainderSum -= numPackets;
            }

            ULONG packetSize = samples * m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;
            if ((samples < m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.SamplesPerPacket - 1) || (samples > m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.SamplesPerPacket + 1))
            {
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Abnormal output packet size, %d samples, frame %u, iso packet %u.", samples, startFrame, i);
            }
            if (transferSize + packetSize > maxTransferSize)
            {
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Transfer size exceeds limit, size %u bytes, limit %u bytes, frame %u, iso packet %u.", transferSize + packetSize, maxTransferSize, startFrame, i);
                packetSize = 0;
            }
            urb->UrbIsochronousTransfer.IsoPacket[i].Offset = transferSize;
            urb->UrbIsochronousTransfer.IsoPacket[i].Length = packetSize;
            transferSize += packetSize;
            LONG packetsCount = InterlockedIncrement(syncPacketsCount);
            if (packetsCount == 1)
            {
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "output state changed from async to sync, frame %d.", startFrame);
            }
        }
        m_outputSyncPosition += transferSize;
    }
    if (m_audioIsochronousEngine->HasInputIsochronousInterface())
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "initialized OUT URB. in sample %I64d, out sample %I64d, startFrame %d, %u bytes", inPosition / m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock, readPosition / m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock, startFrame, transferSize);
    }
    else
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "initialized OUT URB. out sample %I64d, startFrame %d, %u bytes", readPosition / m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock, startFrame, transferSize);
    }
    m_outputReadPosition += transferSize;

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "transferSize = %u, read position = %llu", transferSize, m_outputReadPosition);
    return transferSize;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
StreamObject::CreateMixingEngineThread(
    KPRIORITY priority,
    LONG      wakeUpIntervalUs
)
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    ASSERT(m_deviceContext != nullptr);
    if (m_mixingEngineThread == nullptr)
    {
        m_mixingEngineThread = MixingEngineThread::CreateMixingEngineThread(m_deviceContext, this, 1000);
        IF_TRUE_ACTION_JUMP(m_mixingEngineThread == nullptr, status = STATUS_INSUFFICIENT_RESOURCES, CreateMixingEngineThread_Exit);

        status = m_mixingEngineThread->CreateThread(MixingEngineThreadFunction, priority, wakeUpIntervalUs, m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp);
    }

CreateMixingEngineThread_Exit:

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::TerminateMixingEngineThread()
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (m_mixingEngineThread != nullptr)
    {
        m_mixingEngineThread->Terminate();
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::WakeupMixingEngineThread()
{
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");
    if (m_mixingEngineThread != nullptr)
    {
        m_mixingEngineThread->WakeUp();
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS StreamObject::Wait()
{
    NTSTATUS status = STATUS_UNSUCCESSFUL;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");
    if (m_mixingEngineThread != nullptr)
    {
        const LONG completionProcessor = InterlockedCompareExchange(&m_completionProcessor, -1, -1);
        if (completionProcessor >= 0)
        {
            m_mixingEngineThread->MoveToProcessor((ULONG)completionProcessor);
        }
        status = m_mixingEngineThread->Wait();
        if ((m_deferredCompletions != 0) && (status == STATUS_WAIT_0 + toInt(MixingEngineWaitEventsNumber::TimerEvent)) &&
            IsMixingEngineThreadReady() && !IsTerminateStream())
        {
            // Resume on a timer tick, not on our own completion wakeup. A pipe
            // completing every send inline must not spin at mixer priority.
            const LONG pending = InterlockedExchange(&m_deferredCompletions, 0);
            for (int i = 0; i < toInt(IsoDirection::NumOfIsoDirection); ++i)
            {
                if (pending & (1L << i))
                {
                    NTSTATUS drainStatus = m_audioIsochronousEngine->DrainIsoCompletions(this, static_cast<IsoDirection>(i));
                    if (!NT_SUCCESS(drainStatus))
                    {
                        return drainStatus;
                    }
                }
            }
        }
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit %!STATUS!", status);
    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
StreamStatuses StreamObject::GetStreamStatuses(bool & isProcessIo)
{
    StreamStatuses status;

    WdfSpinLockAcquire(m_positionSpinLock);

    status = static_cast<StreamStatuses>(m_streamStatus);
    if (m_audioIsochronousEngine->HasInputAndOutputIsochronousInterfaces())
    {
        isProcessIo = m_inputLastProcessedIrpIndex == m_outputLastProcessedIrpIndex;
    }
    else
    {
        isProcessIo = true;
    }

    WdfSpinLockRelease(m_positionSpinLock);

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
StreamStatuses StreamObject::GetStreamStatuses()
{
    StreamStatuses status;

    WdfSpinLockAcquire(m_positionSpinLock);

    status = static_cast<StreamStatuses>(m_streamStatus);

    WdfSpinLockRelease(m_positionSpinLock);

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::ClearWakeUpCount()
{
    PAGED_CODE();

    m_threadWakeUpCount = 0LL;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::IncrementWakeUpCount()
{
    PAGED_CODE();

    m_threadWakeUpCount++;
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool StreamObject::IsFirstWakeUp()
{
    PAGED_CODE();

    return (m_threadWakeUpCount <= 1);
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::ResetAsioPositions()
{
    PAGED_CODE();

    InterlockedExchange(&m_overloadDetected, FALSE);
    m_asioReadyPosition = 0LL;
    m_outputAsioBufferedPosition = 0LL;
    m_inputAsioBufferedPosition = 0LL;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::SaveStartPCUs()
{
    ULONGLONG currentTimePC = 0ULL;

    PAGED_CODE();

    m_startPCUs = USBAudioAcxDriverStreamGetCurrentTimeUs(m_deviceContext, &currentTimePC);
    m_elapsedPCUs = 0ULL;
    m_wakeUpDiffPCUs = 0ULL;
    m_lastWakePCUs = m_startPCUs;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::SaveWakeUpTimePCUs(ULONGLONG currentTimePCUs)
{
    PAGED_CODE();

    m_wakeUpDiffPCUs = (currentTimePCUs > m_lastWakePCUs) ? currentTimePCUs - m_lastWakePCUs : 0;
    m_lastWakePCUs += m_wakeUpDiffPCUs;
    m_elapsedPCUs = m_lastWakePCUs - m_startPCUs;
    // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - current time %llu us, elapsed %llu us, wakeup diff %llu us, last wakeup %llu us", currentTimePCUs, m_elapsedPCUs, m_wakeUpDiffPCUs, m_lastWakePCUs);
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONGLONG
StreamObject::GetWakeUpDiffPCUs()
{
    PAGED_CODE();

    return m_wakeUpDiffPCUs;
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONG
StreamObject::EstimateUSBBusTime(
    ULONG usbBusTimeCurrent,
    ULONG wakeupDiffPCUs
)
{
    ULONG usbBusTimeDiff = 0;

    PAGED_CODE();

    if (IsFirstWakeUp())
    {
        // First loop
        usbBusTimeDiff = 0;
        m_usbBusTimeEstimated = 0;
        m_usbBusTimePrev = usbBusTimeCurrent;
    }
    else if (m_usbBusTimeEstimated != 0)
    {
        // If an estimated value was used last time, measure the difference between the estimated value and the current value.
        if ((usbBusTimeCurrent < m_usbBusTimeEstimated) || ((usbBusTimeCurrent - m_usbBusTimeEstimated) > m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp))
        {
            // If the guessed value is wrong, erase it as a fixed value.
            usbBusTimeDiff = 0;
        }
        else
        {
            usbBusTimeDiff = usbBusTimeCurrent - m_usbBusTimeEstimated;
        }
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "USB bus time recovered, current %x prev %x, assuming Tdiff %u", usbBusTimeCurrent, m_usbBusTimePrev, usbBusTimeDiff);
        m_usbBusTimePrev = usbBusTimeCurrent;
        m_usbBusTimeEstimated = 0;
    }
    else if ((usbBusTimeCurrent < m_usbBusTimePrev) || ((usbBusTimeCurrent - m_usbBusTimePrev) > m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp))
    {
        // When an abnormal value is detected in BusTime,the elapsed time is estimated from Performance Counter.
        usbBusTimeDiff = (wakeupDiffPCUs + 500) / 1000;
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Estimating USB bus time from QPC, current %x prev %x, estimated difference %u", usbBusTimeCurrent, m_usbBusTimePrev, usbBusTimeDiff);
        m_deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::BusTimeEstimate, usbBusTimeDiff);
        m_usbBusTimeEstimated = m_usbBusTimePrev + usbBusTimeDiff;
    }
    else
    {
        usbBusTimeDiff = usbBusTimeCurrent - m_usbBusTimePrev;
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "USB bus time is normal, current %x prev %x, assuming Tdiff %u", usbBusTimeCurrent, m_usbBusTimePrev, usbBusTimeDiff);
        m_usbBusTimePrev = usbBusTimeCurrent;
    }

    return usbBusTimeDiff;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::GetCompletedPacket(
    LONGLONG &           inCompletedPacket,
    LONGLONG &           outCompletedPacket,
    CompletionSnapshot * snapshot
)
{
    WdfSpinLockAcquire(m_packetSpinLock);
    inCompletedPacket = m_inputCompletedPacket;
    outCompletedPacket = m_outputCompletedPacket;
    if (snapshot != nullptr)
    {
        *snapshot = m_completionSnapshot;
    }
    WdfSpinLockRelease(m_packetSpinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::GetCompletedPacket(
    bool       isInput,
    LONGLONG & completedPacket
)
{
    WdfSpinLockAcquire(m_packetSpinLock);
    if (isInput)
    {
        completedPacket = m_inputCompletedPacket;
    }
    else
    {
        completedPacket = m_outputCompletedPacket;
    }
    WdfSpinLockRelease(m_packetSpinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::UpdateCompletedPacket(
    bool      isInput,
    ULONG     index,
    ULONG     numberOfPackets,
    ULONG     expiredBytes,
    ULONGLONG expiredInputQpc
)
{
    ULONG currentPacketNumber = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, %s, %u, %u", isInput ? "Input" : "Output", numberOfPackets, index);

    WdfSpinLockAcquire(m_packetSpinLock);
    if (isInput)
    {
        currentPacketNumber = (ULONG)((m_inputCompletedPacket / numberOfPackets) % c_maxIrpNumber);
        m_inputCompletedPacket += numberOfPackets;
        m_completionSnapshot.InputTimeUs = m_completions[toInt(IsoDirection::In)].LastTimeUs();
        m_completionSnapshot.ExpiredInputQpc = expiredInputQpc;
        m_completionSnapshot.ExpiredInputBytes += expiredBytes;
    }
    else
    {
        currentPacketNumber = (ULONG)((m_outputCompletedPacket / numberOfPackets) % c_maxIrpNumber);
        m_outputCompletedPacket += numberOfPackets;
        m_completionSnapshot.OutputTimeUs = m_completions[toInt(IsoDirection::Out)].LastTimeUs();
        m_completionSnapshot.ExpiredOutputBytes += expiredBytes;
        if (!m_audioIsochronousEngine->HasInputIsochronousInterface())
        {
            m_inputCompletedPacket = m_outputCompletedPacket;
        }
    }
    WdfSpinLockRelease(m_packetSpinLock);

    if (currentPacketNumber != index)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "%s current packet number %u does not match transfer index %u", isInput ? "IN" : "OUT", currentPacketNumber, index);
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::DeterminePacket(
    const LONGLONG inCompletedPacket,
    const ULONG    usbBusTimeDiff,
    const ULONG    packetsPerIrp,
    const ULONG    packetsPerMs,
    bool           useCompletedInput
)
{
    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, %llu, %u, %u, %u", inCompletedPacket, usbBusTimeDiff, packetsPerIrp, packetsPerMs);

    if (useCompletedInput)
    {
        const LONGLONG position = m_inputProcessedPacket + m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame;
        m_inputSyncPacket = inCompletedPacket;
        m_inputEstimatedPacket = IsoPacketCursor::WindowsInputTarget(inCompletedPacket, position, packetsPerIrp, c_maxIrpNumber);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " -  In sync packet %llu, estimated packet %llu, completed packet %llu", m_inputSyncPacket, m_inputEstimatedPacket, inCompletedPacket);
    }
    else if (m_inputSyncPacket == inCompletedPacket)
    {
        // If the number of INs completed has not changed since the previous loop,
        // predict the position of the packet to be currently processed according to the USB bus time elapsed since the previous loop.
        LONG packetRoom = (LONG)(m_inputSyncPacket - m_inputEstimatedPacket);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " -  packetRoom %u, In sync packet %llu,  estimated packet %llu", packetRoom, m_inputSyncPacket, m_inputEstimatedPacket);
        if (packetRoom > 0)
        {
            ULONG packetsPerUsbBusTimeDiff = usbBusTimeDiff * packetsPerMs;
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " -  packetRoom %u, usb bus time diff %u, frames per ms %u, packets per usb bus time diff %u", packetRoom, usbBusTimeDiff, m_deviceContext->FramesPerMs, packetsPerUsbBusTimeDiff);
            if (packetRoom > (LONG)packetsPerUsbBusTimeDiff)
            {
                m_inputEstimatedPacket += packetsPerUsbBusTimeDiff;
            }
            else
            {
                m_inputEstimatedPacket += packetRoom;
            }
        }
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " -  In sync packet %llu, estimated packet %llu, completed packet %llu", m_inputSyncPacket, m_inputEstimatedPacket, inCompletedPacket);
    }
    else
    {
        // If an IN is found for the first time in this loop
        m_inputSyncPacket = inCompletedPacket;
        m_inputEstimatedPacket = m_inputSyncPacket - packetsPerIrp;
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " -  In sync packet %llu, estimated packet %llu, completed packet %llu", m_inputSyncPacket, m_inputEstimatedPacket, inCompletedPacket);
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONG StreamObject::PrepareExpiredPackets(
    bool              input,
    IsoPacketCursor & cursor,
    LONGLONG &        bufferedPosition,
    LONGLONG          readyPosition,
    ULONG             packetsPerIrp
)
{
    PAGED_CODE();

    // Use the normal ASIO and ACX copy paths for the missed span, but not
    // the recycled USB buffers. Capture runs before playback on this thread.
    const auto & properties = m_audioIsochronousEngine->GetAudioStreamPropertySet();
    const auto & format = input ? properties.InputProperty : properties.OutputProperty;
    const ULONG  bytesPerFrame = format.BytesPerBlock;
    const ULONG  period = m_audioIsochronousEngine->GetAsioBufferObject()->GetBufferPeriod();
    const ULONG  maxFrames = min(min(period, format.SamplesPerPacket + 1), (ULONG)sizeof(m_gapPacket) / bytesPerFrame);
    if (maxFrames == 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Cannot recover missed audio: %u bytes per frame, period %u", bytesPerFrame, period);
        SetTerminateStream();
        return 0;
    }
    const ULONG  limit = (input ? c_maxIrpNumber : c_maxIrpNumber - 1) * packetsPerIrp;
    const auto   processed = input ? m_inputProcessedPacket : m_outputProcessedPacket;
    const ULONG  index = (ULONG)((processed / packetsPerIrp - 1) % c_maxIrpNumber);
    auto *       buffers = input ? m_inputBuffers : m_outputBuffers;
    ULONG        count = 0;
    ULONG        inputBytes = 0;

    if (input)
    {
        RtlZeroMemory(m_gapPacket, sizeof(m_gapPacket));
    }
    while (count < limit)
    {
        const ULONG bytes = cursor.TakeMissing(readyPosition - bufferedPosition, bytesPerFrame, maxFrames);
        if (bytes == 0)
        {
            break;
        }
        auto & buffer = buffers[count++];
        buffer = {};
        buffer.Irp = index;
        buffer.TransferObject = input ? nullptr : m_outputTransferObject[index];
        if (input)
        {
            buffer.TotalProcessedBytesSoFar = inputBytes;
            inputBytes += bytes;
        }
        buffer.Buffer = m_gapPacket;
        buffer.Length = bytes;
        bufferedPosition += bytes / bytesPerFrame;
    }
    return count;
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool StreamObject::GetPacketBuffer(
    bool              input,
    BUFFER_PROPERTY & buffer,
    ULONG             packetsPerIrp,
    ULONG             offset,
    bool              matchGeneration
)
{
    PAGED_CODE();

    const LONGLONG packet = (input ? m_inputProcessedPacket : m_outputProcessedPacket) - (offset ? 1 : 0);
    const LONGLONG transfer = packet / packetsPerIrp;
    const LONGLONG generation = matchGeneration ? transfer / c_maxIrpNumber + 1 : 0;
    buffer.Irp = (ULONG)(transfer % c_maxIrpNumber);
    buffer.Packet = (ULONG)(packet % packetsPerIrp);
    buffer.PacketId = (ULONG)packet;
    buffer.TransferObject = input ? m_inputTransferObject[buffer.Irp] : m_outputTransferObject[buffer.Irp];
    if ((buffer.TransferObject == nullptr) || !buffer.TransferObject->GetRecordedIsoPacket(buffer.Packet, generation, m_threadWakeUpCount, buffer.Buffer, buffer.Length, buffer.TotalProcessedBytesSoFar))
    {
        // Refresh the completion counts on the next wake before consuming this slot.
        return false;
    }
    if (offset > buffer.Length)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Packet %lld offset %u exceeds length %u", packet, offset, buffer.Length);
        return false;
    }
    buffer.Offset = offset;
    buffer.Length -= offset;
    buffer.TotalProcessedBytesSoFar += offset;
    return true;
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool StreamObject::IsInputPacketAtEstimatedPosition(
    _In_ ULONG inOffsetFrame
)
{
    PAGED_CODE();

    // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - In processed packet %llu, offset %u, estimated packet %llu", m_inputProcessedPacket, inOffsetFrame, m_inputEstimatedPacket);

    return (m_inputProcessedPacket + inOffsetFrame) >= m_inputEstimatedPacket;
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool StreamObject::IsOutputPacketOverlapWithEstimatePosition(
    _In_ const ULONG outLimit,
    _In_ const ULONG inputInterval,
    _In_ const ULONG outputInterval
)
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - Out processed packet %llu, estimated packet %llu, out limit %u", m_outputProcessedPacket, m_inputEstimatedPacket, outLimit);

    if (inputInterval == outputInterval)
    {
        // Use Input m_inputEstimatedPacket
        return m_outputProcessedPacket >= (m_inputEstimatedPacket + outLimit);
    }
    else if (inputInterval > outputInterval)
    {
        return m_outputProcessedPacket >= ((m_inputEstimatedPacket << (inputInterval - outputInterval)) + outLimit);
    }
    else // (inputInterval < outputInterval)
    {
        return (m_outputProcessedPacket << (outputInterval - inputInterval)) >= (m_inputEstimatedPacket + (outLimit << (outputInterval - inputInterval)));
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool StreamObject::IsOutputPacketAtEstimatedPosition(
    _In_ const ULONG inputInterval,
    _In_ const ULONG outputInterval
)
{
    bool result = false;
    PAGED_CODE();

    if (inputInterval == 0)
    {
        // When input is disabled, m_inputEstimatedPacket is also generated by the output side, so the interval is not used.
        result = (m_outputProcessedPacket >= m_inputEstimatedPacket);
    }
    else
    {
        if (inputInterval == outputInterval)
        {
            result = (m_outputProcessedPacket >= m_inputEstimatedPacket);
        }
        else if (inputInterval > outputInterval)
        {
            result = (m_outputProcessedPacket >= (m_inputEstimatedPacket << (inputInterval - outputInterval)));
        }
        else // (inputInterval < outputInterval)
        {
            result = (m_outputProcessedPacket << (outputInterval - inputInterval)) >= m_inputEstimatedPacket;
        }
    }
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - Out processed packet %llu, estimated packet %llu, sync packet %llu, result %!bool!", m_outputProcessedPacket, m_inputEstimatedPacket, m_inputSyncPacket, result);

    return result;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::IncrementInputProcessedPacket(
)
{
    PAGED_CODE();

    m_inputProcessedPacket++;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::IncrementOutputProcessedPacket()
{
    PAGED_CODE();

    m_outputProcessedPacket++;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::CheckInputStability(
    ULONG index,
    ULONG numberOfPacketsInThisIrp,
    ULONG startFrameInThisIrp,
    ULONG transferredBytesInThisIrp,
    ULONG invalidPacket
)
{
    ULONG transferredSamplesInThisIrp = transferredBytesInThisIrp / m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock;

    WdfSpinLockAcquire(m_positionSpinLock);
    m_inputLastProcessedIrpIndex = index;
    m_inputCompletedPosition += transferredSamplesInThisIrp;

    if (!(m_streamStatus & toInt(StreamStatuses::InputStable)))
    {
        if (invalidPacket == 0)
        {
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "now input may be stable, frame %d, transferred bytes %d.", startFrameInThisIrp, transferredBytesInThisIrp);
            InterlockedOr(reinterpret_cast<volatile LONG *>(&m_streamStatus), toInt(StreamStatuses::InputStable));
            if ((m_streamStatus & toInt(StreamStatuses::OutputStable)) != 0)
            {
                WdfSpinLockRelease(m_positionSpinLock);
                return false;
            }
        }
        else
        {
            WdfSpinLockRelease(m_positionSpinLock);
            return false;
        }
    }
    else
    {
        // If an abnormally small number of packets arrive after stabilization, it will raise an error and reset.
        // abnormally small number = 1 sample or less per packet.
        if (((m_deviceContext->DeviceClass == USB_AUDIO_CLASS) || (m_deviceContext->DeviceProtocol == NS_USBAudio0200::AF_VERSION_02_00)) &&
            (transferredSamplesInThisIrp < numberOfPacketsInThisIrp))
        {
            WdfSpinLockRelease(m_positionSpinLock);
            // return STATUS_UNSUCCESSFUL;
            return false;
        }
    }
    WdfSpinLockRelease(m_positionSpinLock);

    return true;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::UpdatePositionsIn(ULONG length)
{
    WdfSpinLockAcquire(m_positionSpinLock);
    m_inputWritePosition += length;
    m_inputSyncPosition += length;
    ++m_inputValidPackets;
    WdfSpinLockRelease(m_positionSpinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG StreamObject::UpdatePositionsFeedback(
    TransferObject * transferObject,
    ULONG            feedbackSum,
    ULONG            validFeedback
)
{
    if (validFeedback == 0)
    {
        // Fall back to the calculated OUT size without losing the fractional sample.
        transferObject->SetFeedbackSamples(0);
        return 0;
    }

    feedbackSum <<= (m_audioIsochronousEngine->GetAudioStreamPropertySet().FeedbackProperty.FeedbackInterval - 1);
    feedbackSum += m_feedbackRemainder;
    const bool highSpeed = (m_deviceContext->IsDeviceSuperSpeed && m_deviceContext->SuperSpeedCompatible) || m_deviceContext->IsDeviceHighSpeed;
    const ULONG scale = highSpeed ? 0x10000 : 0x4000; // 16.16 at high speed, 10.14 at full speed
    const ULONG samples = feedbackSum / scale;
    m_feedbackRemainder = feedbackSum % scale;
    m_feedbackPosition += samples;
    transferObject->SetFeedbackSamples(samples);
    return samples;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetInputStable()
{
    if (!(m_streamStatus & toInt(StreamStatuses::InputStable)))
    {
        InterlockedOr(reinterpret_cast<volatile LONG *>(&m_streamStatus), toInt(StreamStatuses::InputStable));
    }
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetOutputStable()
{
    if (!(m_streamStatus & toInt(StreamStatuses::OutputStable)))
    {
        InterlockedOr(reinterpret_cast<volatile LONG *>(&m_streamStatus), toInt(StreamStatuses::OutputStable));
    }
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetInputStreaming()
{
    if (!(m_streamStatus & toInt(StreamStatuses::InputStreaming)))
    {
        InterlockedOr(reinterpret_cast<volatile LONG *>(&m_streamStatus), toInt(StreamStatuses::InputStreaming));
    }
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetOutputStreaming(
    ULONG Index,
    ULONG LockDelayCount
)
{
    if (LockDelayCount == 0)
    {
        if (!(m_streamStatus & toInt(StreamStatuses::OutputStreaming)))
        {
            InterlockedOr(reinterpret_cast<volatile LONG *>(&m_streamStatus), toInt(StreamStatuses::OutputStreaming));
        }
    }
    WdfSpinLockAcquire(m_positionSpinLock);
    m_outputLastProcessedIrpIndex = Index;
    WdfSpinLockRelease(m_positionSpinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::IsIoSteady()
{
    bool isIoSteady = false;

    WdfSpinLockAcquire(m_positionSpinLock);

    isIoSteady = (m_streamStatus == (ULONG)toInt(c_ioSteady));

    WdfSpinLockRelease(m_positionSpinLock);

    return isIoSteady;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::TrackEmptyInputUrb(
    bool empty
)
{
    // A late completion has been seen to leave one URB unaccessed; a device that stops sending
    // leaves every URB empty, and is not padded with silence for more than this many URBs.
    const LONG c_maxReplacedEmptyInputUrbs = 2;

    if (!empty)
    {
        InterlockedExchange(&m_emptyInputUrbCount, 0);
        return false;
    }

    if (m_emptyInputUrbCount > c_maxReplacedEmptyInputUrbs)
    {
        return false;
    }

    return InterlockedIncrement(&m_emptyInputUrbCount) <= c_maxReplacedEmptyInputUrbs;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetFeedbackStale(
    const ULONG startFrame,
    const ULONG feedbackValue
)
{
    if (!m_feedbackStable)
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "now feedback may be stable, frame %u, value %08x.", startFrame, feedbackValue);
        m_feedbackStable = true;
    }
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::IsFeedbackStable()
{
    return m_feedbackStable;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::AddCompensateSamples(
    LONG nonFeedbackSamples
)
{
    m_compensateSamples += nonFeedbackSamples;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool StreamObject::IsTerminateStream()
{
    return InterlockedCompareExchange(&m_isTerminateStream, 0, 0) ? true : false;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void StreamObject::SetTerminateStream()
{
    InterlockedExchange(&m_isTerminateStream, (ULONG) true);
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool StreamObject::IsMixingEngineThreadReady()
{
    PAGED_CODE();

    return InterlockedCompareExchange(&m_isMixingEngineThreadReady, 0, 0) ? true : false;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::SetMixingEngineThreadReady()
{
    PAGED_CODE();

    InterlockedExchange(&m_isMixingEngineThreadReady, (ULONG) true);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG StreamObject::CompletionWarningThresholdUs()
{
    // 2 * 1000 microseconds, margin of 500 microseconds.
    return (ULONG)((m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * 2 * 1000) - 500);
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::CheckOutputLead(ULONG inputInterval, ULONG outputInterval)
{
    PAGED_CODE();

    if (c_maxIrpNumber <= 2)
    {
        return;
    }

    // Compare USB time, not packet counts: the two endpoints can have different intervals.
    const auto &   latency = m_audioIsochronousEngine->GetUsbLatency();
    const ULONG    framesPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * m_deviceContext->FramesPerMs;
    const ULONG    minimum = min(latency.OutputOffsetFrame, (c_maxIrpNumber - 2) * framesPerIrp - 1);
    const LONGLONG lead = (m_outputProcessedPacket << (outputInterval - 1)) - (m_inputProcessedPacket << (inputInterval - 1)) - latency.InputOffsetFrame - framesPerIrp;
    if (lead < minimum)
    {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Low output lead %lld, minimum %u USB frames (%u per ms)", lead, minimum, m_deviceContext->FramesPerMs);
        m_deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::LowOutputLead, (ULONG)min(minimum - lead, MAXULONG));
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::ReportPacketLoopReason(
    LPCSTR           label,
    PacketLoopReason packetLoopReason
)
{
    PAGED_CODE();

    switch (packetLoopReason)
    {
    case PacketLoopReason::ContinueLoop:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ContinueLoop", label);
        break;
    case PacketLoopReason::ExitLoopListCycleCompleted:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopListCycleCompleted", label);
        break;
    case PacketLoopReason::ExitLoopAsioNotifyTimeExceeded:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopAsioNotifyTimeExceeded", label);
        break;
    case PacketLoopReason::ExitLoopPacketEstimateReached:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopPacketEstimateReached", label);
        break;
    case PacketLoopReason::ExitLoopNoMoreAsioBuffers:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopNoMoreAsioBuffers", label);
        break;
    case PacketLoopReason::ExitLoopAtAsioBoundary:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopAtAsioBoundary", label);
        break;
    case PacketLoopReason::ExitLoopAfterSafetyOffset:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopAfterSafetyOffset", label);
        break;
    case PacketLoopReason::ExitLoopAtInSync:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopAtInSync", label);
        break;
    case PacketLoopReason::ExitLoopToPreventOutOverlap:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopToPreventOutOverlap", label);
        break;
    case PacketLoopReason::ExitLoopPacketUnavailable:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: ExitLoopPacketUnavailable", label);
        break;
    default:
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%s: packetLoopReason is illegal.", label);
        break;
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::ClearOutputBuffer(
    UACSampleFormat currentSampleFormat,
    PUCHAR          outBuffer,
    ULONG /* outChannels */,
    ULONG bytesPerBlock,
    ULONG samples
)
{
    PAGED_CODE();
    switch (currentSampleFormat)
    {
    case UACSampleFormat::UAC_SAMPLE_FORMAT_PCM:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEEE_FLOAT:
        RtlZeroMemory(outBuffer, samples * bytesPerBlock);
        break;
    default:
        // TBD
        // Clear with zeros according to the audio format.
        RtlZeroMemory(outBuffer, samples * bytesPerBlock);
        break;
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::MixingEngineThreadFunction(
    PDEVICE_CONTEXT deviceContext,
    WorkerThread *  thisThread
)
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    MixingEngineThread * mixingEngineThread = (MixingEngineThread *)thisThread;
    StreamObject *       streamObject = mixingEngineThread->GetStreamObject();

    ASSERT(streamObject != nullptr);
    ASSERT(streamObject->m_deviceContext != nullptr);
    ASSERT(streamObject->m_deviceContext == deviceContext);

    const bool hasInputIsochronousInterface = streamObject->m_audioIsochronousEngine->HasInputIsochronousInterface();
    const bool hasOutputIsochronousInterface = streamObject->m_audioIsochronousEngine->HasOutputIsochronousInterface();

    if (deviceContext->UsbAudioConfiguration->IsEnableASIO())
    {
        streamObject->MixingEngineThreadMain(deviceContext);
    }
    else if (hasInputIsochronousInterface && !hasOutputIsochronousInterface)
    {
        streamObject->MixingEngineInputThreadMainWithoutASIO(deviceContext);
    }
    else if (!hasInputIsochronousInterface && hasOutputIsochronousInterface)
    {
        streamObject->MixingEngineOutputThreadMainWithoutASIO(deviceContext);
    }
    else
    {
        streamObject->MixingEngineThreadMainWithoutASIO(deviceContext);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::MixingEngineThreadMain(
    PDEVICE_CONTEXT deviceContext
)
{
    enum class RingLoss
    {
        None,
        Estimated,
        Confirmed
    };

    ULONGLONG       currentTimePCUs = 0ULL;
    ULONGLONG       currentTimePC = 0ULL;
    const bool      hasInputIsochronousInterface = m_audioIsochronousEngine->HasInputIsochronousInterface();
    const bool      hasOutputIsochronousInterface = m_audioIsochronousEngine->HasOutputIsochronousInterface();
    const ULONG     inputInterval = m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     outputInterval = m_audioIsochronousEngine->GetOutputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     inputPacketsPerMs = hasInputIsochronousInterface ? m_deviceContext->FramesPerMs >> (inputInterval - 1) : 0;
    const ULONG     outputPacketsPerMs = hasOutputIsochronousInterface ? m_deviceContext->FramesPerMs >> (outputInterval - 1) : 0;
    const ULONG     outputPacketUs = outputPacketsPerMs ? 1000 / outputPacketsPerMs : 0;
    const ULONG     inputPacketsPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * inputPacketsPerMs;
    const ULONG     outputPacketsPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * outputPacketsPerMs;
    const ULONG     numIrp = c_maxIrpNumber;
    bool            safetyOffsetApplied = false;
    IsoPacketCursor inputCursor{};
    IsoPacketCursor outputCursor{};
    RingLoss        ringLoss = RingLoss::None;
    ULONGLONG       lastAsioNotifyPCUs = 0ULL;
    ULONGLONG       lastWarnedCompletionUs = 0;
    ULONGLONG       lastInProcessedPCUs = 0ULL;
    LONG            curAsioMeasuredPeriodUs = 0;
    LONG            prevAsioMeasuredPeriodUs = 0;
    bool            outputReadyInThisPeriod = false;
    LONG            outputReadyDelayUs = 0;
    LARGE_INTEGER   timerExpired = {0};
    LONGLONG        inBuffersTotalCount = 0ULL;
    LONGLONG        outBuffersTotalCount = 0ULL;
    LONGLONG        asioNotifyCount = 0LL;
    const ULONG     basePacketsPerIrp = hasInputIsochronousInterface ? inputPacketsPerIrp : outputPacketsPerIrp;
    const ULONG     basePacketsPerMs = hasInputIsochronousInterface ? inputPacketsPerMs : outputPacketsPerMs;

    PAGED_CODE();

    for (;;)
    {
        NTSTATUS wakeupReason = STATUS_SUCCESS;
        bool     isProcessIo = false;
        PKEVENT  outputReadyEvent = nullptr;

        m_audioIsochronousEngine->AcquireAsioWaitLock();
        if (m_audioIsochronousEngine->GetAsioBufferObject() != nullptr)
        {
            outputReadyEvent = m_audioIsochronousEngine->GetAsioBufferObject()->GetOutputReadyEvent();
            if (outputReadyEvent != nullptr)
            {
                ObReferenceObject(outputReadyEvent);
                m_mixingEngineThread->SetOutputReadyEvent(outputReadyEvent);
            }
        }
        m_audioIsochronousEngine->ReleaseAsioWaitLock();

        wakeupReason = Wait();

        if (outputReadyEvent != nullptr)
        {
            m_mixingEngineThread->SetOutputReadyEvent(nullptr);
            ObDereferenceObject(outputReadyEvent);
            outputReadyEvent = nullptr;
        }

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "MaxingEngineThreadMain() WakeUp reason = %d", static_cast<int>(wakeupReason));

        // If the wakeup result is an error, exit.
        if (!NT_SUCCESS(wakeupReason) || (wakeupReason == STATUS_WAIT_0) || IsTerminateStream())
        {
            break;
        }

        if (!IsMixingEngineThreadReady())
        {
            //
            // Ignore overloads detected in the DPC before the mixing engine thread is ready.
            //
            InterlockedExchange(&m_overloadDetected, FALSE);
            continue;
        }

        // Get the current status of stream.
        StreamStatuses streamStatus = GetStreamStatuses(isProcessIo);

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "GetStreamStatuses() %s, %d", isProcessIo ? "true" : "false", static_cast<int>(streamStatus));

        // Updated valid wake-up count.
        // Since timerExpired and ThreadWakeup are initialized and updated at the same time, they will be made common.
        IncrementWakeUpCount();

        // Gets highly accurate current time based on KeQueryPerformanceCounter.
        currentTimePCUs = USBAudioAcxDriverStreamGetCurrentTimeUs(deviceContext, &currentTimePC);

        SaveWakeUpTimePCUs(currentTimePCUs);

        ULONG pcDiffUs = static_cast<ULONG>(GetWakeUpDiffPCUs());

        // Use WdfUsbTargetDeviceRetrieveCurrentFrameNumber() instead of USB_BUS_INTERFACE_USBDI_V1::QueryBusTime().
        // Use USB bus time for control
        ULONG usbBusTimeCurrent = GetCurrentFrame(deviceContext);

        // Guess USB bus time so that you can respond even if the obtained USB bus time is an abnormal value.
        ULONG usbBusTimeDiff = EstimateUSBBusTime(usbBusTimeCurrent, pcDiffUs);

        LONGLONG inCompletedPacket = 0LL;  // IN Number of packets that have been transferred isochronous
        LONGLONG outCompletedPacket = 0LL; // OUT Number of packets that have been transferred isochronous
        // Keep the same ASIO session from packet selection through the copies and notification.
        m_audioIsochronousEngine->AcquireAsioWaitLock();
        CompletionSnapshot snapshot{};
        GetCompletedPacket(inCompletedPacket, outCompletedPacket, &snapshot);
        const ULONGLONG lastCompletionUs = hasInputIsochronousInterface ? snapshot.InputTimeUs : snapshot.OutputTimeUs;
        if ((streamStatus == c_ioSteady) && lastCompletionUs && (lastCompletionUs != lastWarnedCompletionUs) &&
            (currentTimePCUs > lastCompletionUs) && (currentTimePCUs - lastCompletionUs > CompletionWarningThresholdUs()))
        {
            lastWarnedCompletionUs = lastCompletionUs;
            const ULONGLONG elapsed = currentTimePCUs - lastCompletionUs;
            TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Mixer time since %s completion %llu us", hasInputIsochronousInterface ? "IN" : "OUT", elapsed);
            m_deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::MixerWait, (ULONG)min(elapsed, MAXULONG));
        }

        const bool handleAsioBuffer = ((streamStatus == c_ioSteady) && (m_audioIsochronousEngine->GetAsioBufferObject() != nullptr) && m_audioIsochronousEngine->GetAsioBufferObject()->IsRecBufferReady() && (m_outputRequireZeroFill == 0) && !IsFirstWakeUp());

        const bool initializing = (m_audioIsochronousEngine->GetAsioBufferObject() != nullptr) && m_audioIsochronousEngine->GetAsioBufferObject()->IsInitialized();
        if (initializing)
        {
            m_asioReadyPosition = 0LL;
            m_outputAsioBufferedPosition = 0LL;
            m_inputAsioBufferedPosition = 0LL;
            lastAsioNotifyPCUs = 0;
            asioNotifyCount = 0;
            outputReadyInThisPeriod = false;
            outputReadyDelayUs = 0;
            prevAsioMeasuredPeriodUs = 0;
        }

        if ((InterlockedExchange(&m_overloadDetected, FALSE) != FALSE) && handleAsioBuffer)
        {
            m_audioIsochronousEngine->GetAsioBufferObject()->SetRecDeviceStatus(DeviceStatuses::OverloadDetected);
        }

        LONGLONG playReadyPosition = {0};
        if ((m_audioIsochronousEngine->GetAsioBufferObject() != nullptr) && m_audioIsochronousEngine->GetAsioBufferObject()->IsRecBufferReady())
        {
            const ULONG period = m_audioIsochronousEngine->GetAsioBufferObject()->GetBufferPeriod();
            m_asioReadyPosition += m_audioIsochronousEngine->GetAsioBufferObject()->UpdateReadyPosition();

            if (m_audioIsochronousEngine->GetAsioBufferObject()->IsUserSpaceThreadOutputReady())
            {

                playReadyPosition = m_asioReadyPosition + (period * 2);
                // OutputReady can still belong to the previous buffer while the host is waking up.
                if (!outputReadyInThisPeriod && lastAsioNotifyPCUs && (m_asioReadyPosition >= asioNotifyCount * period) && (currentTimePCUs > lastAsioNotifyPCUs))
                {
                    outputReadyInThisPeriod = true;
                    outputReadyDelayUs = (LONG)min(currentTimePCUs - lastAsioNotifyPCUs, MAXLONG);
                    const LONG thresholdUs = (LONG)(period * 1000000LL / m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleRate) + 1500;
                    if (outputReadyDelayUs > thresholdUs)
                    {
                        TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Time to observe ASIO output ready %d us, threshold %d us", outputReadyDelayUs, thresholdUs);
                        deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::OutputReadyDelay, outputReadyDelayUs);
                    }
                }
            }
            else
            {
                playReadyPosition = m_asioReadyPosition + period;
            }
        }

        // Windows duplex playback follows capture. The millisecond USB clock
        // can't subdivide a 1 ms transfer, so waiting another tick costs a
        // whole transfer of playback lead. Keep ASIO's own pacing unchanged.
        const bool useCompletedInput = (streamStatus == c_ioSteady) && hasInputIsochronousInterface && hasOutputIsochronousInterface &&
                                       (basePacketsPerIrp == basePacketsPerMs) && (m_audioIsochronousEngine->GetAsioBufferObject() == nullptr) &&
                                       (inCompletedPacket * outputPacketsPerMs == outCompletedPacket * inputPacketsPerMs);
        DeterminePacket(inCompletedPacket, usbBusTimeDiff, basePacketsPerIrp, basePacketsPerMs, useCompletedInput);

        ULONG            inBuffersCount = 0;
        ULONG            outBuffersCount = 0;
        PacketLoopReason inLoopExitReason = PacketLoopReason::ContinueLoop;
        PacketLoopReason outLoopExitReason = PacketLoopReason::ContinueLoop;

        const bool trackDeadlines = handleAsioBuffer && !initializing && hasInputIsochronousInterface && (safetyOffsetApplied || !hasOutputIsochronousInterface);
        if (!trackDeadlines)
        {
            inputCursor.MissingBytes = 0;
            outputCursor.MissingBytes = 0;
            ringLoss = RingLoss::None;
        }
        else
        {
            // IN data survives until its slot is filled again. In duplex,
            // OUT must already be mixed when its transfer completes.
            const LONGLONG oldestInput = inCompletedPacket - inputPacketsPerIrp * numIrp;
            const LONGLONG nextInput = inputCursor.NextPacket(m_inputProcessedPacket);
            const LONGLONG nextOutput = outputCursor.NextPacket(m_outputProcessedPacket);
            const bool overrun = inputCursor.Expire(oldestInput, snapshot.ExpiredInputBytes, m_inputProcessedPacket);
            const bool underrun = hasOutputIsochronousInterface && outputCursor.Expire(outCompletedPacket, snapshot.ExpiredOutputBytes, m_outputProcessedPacket);
            if ((ringLoss != RingLoss::Confirmed) && (overrun || underrun))
            {
                if (underrun)
                {
                    TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "USB output underrun: next packet %lld, completed %lld, missing %lld bytes", nextOutput, outCompletedPacket, outputCursor.MissingBytes);
                }
                if (overrun)
                {
                    TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "USB input overrun: next packet %lld, oldest %lld, missing %lld bytes", nextInput, oldestInput, inputCursor.MissingBytes);
                }
                deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::BufferOverrun, toULONG(underrun ? IsoDirection::Out : IsoDirection::In));
                if (ringLoss == RingLoss::None)
                {
                    m_audioIsochronousEngine->GetAsioBufferObject()->SetRecDeviceStatus(DeviceStatuses::OverloadDetected);
                }
                ringLoss = RingLoss::Confirmed;
            }
            else if ((ringLoss != RingLoss::None) && inputCursor.HasTransferInHand(m_inputProcessedPacket, oldestInput, inputPacketsPerIrp) &&
                     (!hasOutputIsochronousInterface || outputCursor.HasTransferInHand(m_outputProcessedPacket, outCompletedPacket, outputPacketsPerIrp)))
            {
                ringLoss = RingLoss::None;
            }
        }

        IsoCaptureTime missingInput{};
        if (isProcessIo)
        {
            if (inputCursor.MissingBytes)
            {
                // Silence covers the retired audio, not the new data in the same slots.
                const auto & properties = m_audioIsochronousEngine->GetAudioStreamPropertySet();
                missingInput.EndQpc = snapshot.ExpiredInputQpc;
                missingInput.Bytes = (ULONG)min(inputCursor.MissingBytes, MAXULONG);
                const ULONG frames = missingInput.Bytes / properties.InputProperty.BytesPerBlock;
                missingInput.PeriodQpc = frames * (ULONGLONG)deviceContext->PerformanceCounterFrequency.QuadPart / properties.AudioProperty.SampleRate;
                const LONGLONG ready = m_asioReadyPosition + m_audioIsochronousEngine->GetAsioBufferObject()->GetBufferPeriod();
                inBuffersCount = PrepareExpiredPackets(true, inputCursor, m_inputAsioBufferedPosition, ready, inputPacketsPerIrp);
            }
            if (outputCursor.MissingBytes)
            {
                outBuffersCount = PrepareExpiredPackets(false, outputCursor, m_outputAsioBufferedPosition, playReadyPosition, outputPacketsPerIrp);
            }
            // A host buffer boundary can split the same USB packet more than once.
            while (!inputCursor.MissingBytes && (inBuffersCount < (inputPacketsPerIrp * numIrp)))
            {
                ULONG inOffsetFrame = m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame;

                if (IsInputPacketAtEstimatedPosition(inOffsetFrame))
                {
                    // Processing position reaches current position prediction
                    inLoopExitReason = PacketLoopReason::ExitLoopPacketEstimateReached;
                    break;
                }

                LONGLONG creditBytes = MAXULONG;
                if (handleAsioBuffer)
                {
                    const LONGLONG asioRemainSamples = (m_asioReadyPosition + m_audioIsochronousEngine->GetAsioBufferObject()->GetBufferPeriod()) - m_inputAsioBufferedPosition;
                    if (asioRemainSamples <= 0)
                    {
                        inLoopExitReason = PacketLoopReason::ExitLoopNoMoreAsioBuffers;
                        break;
                    }
                    creditBytes = min(asioRemainSamples, MAXULONG) * (LONGLONG)m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock;
                }
                auto & buffer = m_inputBuffers[inBuffersCount];
                if (!GetPacketBuffer(true, buffer, inputPacketsPerIrp, inputCursor.Offset, trackDeadlines))
                {
                    inLoopExitReason = PacketLoopReason::ExitLoopPacketUnavailable;
                    break;
                }
                if (!inputCursor.Offset)
                {
                    IncrementInputProcessedPacket();
                }
                buffer.Length = inputCursor.Take(buffer.Length, creditBytes);
                if (handleAsioBuffer)
                {
                    m_inputAsioBufferedPosition += buffer.Length / m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock;
                }
                if (m_inputBuffers[inBuffersCount].Length > (m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MaxSamplesPerPacket * m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock))
                {
                    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "IN buffer %u packet size %u exceeded max", inBuffersCount, m_inputBuffers[inBuffersCount].Length);
                }
                ++inBuffersCount;
                ++inBuffersTotalCount;

                if (inputCursor.Offset)
                {
                    // Exit loop if ASIO buffer boundary is reached
                    inLoopExitReason = PacketLoopReason::ExitLoopAtAsioBoundary;
                    break;
                }
            }
            ReportPacketLoopReason("IN loop", inLoopExitReason);

            LONGLONG startupTarget = 0;
            if (!safetyOffsetApplied && hasOutputIsochronousInterface)
            {
                const auto & latency = m_audioIsochronousEngine->GetUsbLatency();
                const ULONG  offsets = latency.InputOffsetFrame + latency.OutputOffsetFrame;
                const bool   hasAsioBuffers = m_audioIsochronousEngine->GetAsioBufferObject() != nullptr;
                if (hasInputIsochronousInterface && !hasAsioBuffers)
                {
                    const LONGLONG inputFrame = m_inputProcessedPacket << (inputInterval - 1);
                    const ULONG    framesPerIrp = outputPacketsPerIrp << (outputInterval - 1);
                    startupTarget = IsoPacketCursor::WindowsOutputTarget(inputFrame, framesPerIrp, numIrp, offsets);
                }
                else
                {
                    startupTarget = offsets + (hasAsioBuffers ? 1 : 2) * outputPacketsPerIrp;
                }
            }

            while (!outputCursor.MissingBytes && (outBuffersCount < (c_maxIrpNumber - 1) * outputPacketsPerIrp))
            {
                if (!safetyOffsetApplied)
                {
                    if ((m_outputProcessedPacket << (outputInterval - 1)) >= startupTarget)
                    {
                        outLoopExitReason = PacketLoopReason::ExitLoopAfterSafetyOffset;
                        safetyOffsetApplied = true;
                        break;
                    }
                }
                else if (hasInputIsochronousInterface && hasOutputIsochronousInterface)
                {
                    // Perform the sync evaluation only when both input and output isochronous transfer interfaces are present.
                    ASSERT(inputInterval != 0);
                    ASSERT(outputInterval != 0);

                    ULONGLONG inAdjustedBuffersCount = inBuffersCount;
                    ULONGLONG outAdjustedBuffersCount = outBuffersCount;

                    if (inputInterval > outputInterval)
                    {
                        inAdjustedBuffersCount <<= (inputInterval - outputInterval);
                    }
                    else if (outputInterval > inputInterval)
                    {
                        outAdjustedBuffersCount <<= (outputInterval - inputInterval);
                    }

                    // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outputInterval %llu, inputInterval %llu, inAdjustedBuffersCount %llu, outAdjustedBuffersCount %llu", outputInterval, inputInterval, inAdjustedBuffersCount, outAdjustedBuffersCount);

                    if (((streamStatus != StreamStatuses::IoSteady) || !handleAsioBuffer) && (outAdjustedBuffersCount >= inAdjustedBuffersCount))
                    {
                        // If do not preceding processing of OUT, exit the loop when synchronized with IN.
                        outLoopExitReason = PacketLoopReason::ExitLoopAtInSync;
                        break;
                    }
                    else
                    {
                        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - out buffers total count %llu, in buffers total count %llu, ioStable 0x%x", outBuffersTotalCount, inBuffersTotalCount, toInt(streamStatus));
                    }
                }

                if (hasInputIsochronousInterface)
                {
                    // input enable
                    ULONG outLimit = (c_maxIrpNumber - 1) * outputPacketsPerIrp;
                    if (IsOutputPacketOverlapWithEstimatePosition(outLimit, inputInterval, outputInterval))
                    {
                        // Prevents OUT processing from going around once the buffer and reaching the currently processed position
                        outLoopExitReason = PacketLoopReason::ExitLoopToPreventOutOverlap;
                        break;
                    }
                }
                else
                {
                    // input disable
                    if (IsOutputPacketAtEstimatedPosition(inputInterval, outputInterval))
                    {
                        // Processing position reaches current position prediction
                        outLoopExitReason = PacketLoopReason::ExitLoopPacketEstimateReached;
                        break;
                    }
                }
                LONGLONG creditBytes = MAXULONG;
                if (handleAsioBuffer)
                {
                    const LONGLONG asioRemainSamples = playReadyPosition - m_outputAsioBufferedPosition;
                    if (asioRemainSamples <= 0)
                    {
                        outLoopExitReason = PacketLoopReason::ExitLoopNoMoreAsioBuffers;
                        break;
                    }
                    creditBytes = min(asioRemainSamples, MAXULONG) * (LONGLONG)m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;
                }
                auto & buffer = m_outputBuffers[outBuffersCount];
                if (!GetPacketBuffer(false, buffer, outputPacketsPerIrp, outputCursor.Offset, trackDeadlines))
                {
                    outLoopExitReason = PacketLoopReason::ExitLoopPacketUnavailable;
                    break;
                }
                // Test the first actual write, not a wake while waiting for host credit.
                if (trackDeadlines && (ringLoss == RingLoss::None) && !outBuffersCount && buffer.Length &&
                    outputCursor.PastOutputDeadline(m_outputProcessedPacket, outCompletedPacket, outputPacketsPerIrp, outputPacketUs, snapshot.OutputTimeUs, currentTimePCUs))
                {
                    TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Estimated ASIO output underrun at sample %lld: next packet %lld, completed %lld, elapsed %llu us", m_outputAsioBufferedPosition, outputCursor.NextPacket(m_outputProcessedPacket), outCompletedPacket, currentTimePCUs - snapshot.OutputTimeUs);
                    m_audioIsochronousEngine->GetAsioBufferObject()->SetRecDeviceStatus(DeviceStatuses::OverloadDetected);
                    ringLoss = RingLoss::Estimated;
                }
                if (!outputCursor.Offset)
                {
                    IncrementOutputProcessedPacket();
                }
                buffer.Length = outputCursor.Take(buffer.Length, creditBytes);
                if (handleAsioBuffer)
                {
                    m_outputAsioBufferedPosition += buffer.Length / m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;
                }
                ++outBuffersCount;
                ++outBuffersTotalCount;

                if (outputCursor.Offset)
                {
                    // Exit loop if ASIO buffer boundary is reached
                    outLoopExitReason = PacketLoopReason::ExitLoopAtAsioBoundary;
                    break;
                }
            }
            ReportPacketLoopReason("OUT loop", outLoopExitReason);
        }
        if (hasInputIsochronousInterface && !handleAsioBuffer && (inBuffersCount == 0))
        {
            LONG inProcessPeriodUs = (LONG)(currentTimePCUs - lastInProcessedPCUs);
            if ((lastInProcessedPCUs != 0) && (inProcessPeriodUs > (LONG)(m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * numIrp + m_audioIsochronousEngine->GetAudioStreamPropertySet().InternalParameters.FirstPacketLatency) * 1000))
            {
                // If the IN has not been processed for a long period of time, perform a bus reset.
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Thread interval (%uus) exceeded IRP cycle time (%uus) on first buffer, last loop exit reason in %u, out %u.", inProcessPeriodUs, (m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * numIrp) * 1000, static_cast<ULONG>(inLoopExitReason), static_cast<ULONG>(outLoopExitReason));
                m_audioIsochronousEngine->ReleaseAsioWaitLock();
                break;
            }
            if ((GetStreamStatuses() != c_ioStreaming) ||
                (m_inputTransferObject[0]->GetLockDelayCount() != 0) ||
                (hasOutputIsochronousInterface && (m_outputTransferObject[0]->GetLockDelayCount() != 0)))
            {
                lastInProcessedPCUs = currentTimePCUs;
            }
        }
        else
        {
            lastInProcessedPCUs = currentTimePCUs;
        }

        if ((streamStatus == c_ioSteady) && safetyOffsetApplied && hasInputIsochronousInterface && hasOutputIsochronousInterface)
        {
            CheckOutputLead(inputInterval, outputInterval);
        }

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - In buffers count %u, ioStable 0x%x, inLoopExitReason %u", inBuffersCount, static_cast<ULONG>(streamStatus), static_cast<ULONG>(inLoopExitReason));
        if ((streamStatus == c_ioSteady) && hasInputIsochronousInterface)
        {
            for (ULONG bufIndex = 0; bufIndex < inBuffersCount; ++bufIndex)
            {
                if (!m_inputBuffers[bufIndex].Length)
                {
                    continue;
                }
                if (handleAsioBuffer)
                {
                    m_audioIsochronousEngine->GetAsioBufferObject()->CopyToAsioFromInputData(
                        m_inputBuffers[bufIndex].Buffer + m_inputBuffers[bufIndex].Offset,
                        m_inputBuffers[bufIndex].Length,
                        m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock,
                        m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerSample
                    );
                }

                if (m_audioIsochronousEngine->GetRtPacketObject() != nullptr)
                {
                    m_audioIsochronousEngine->AcquireStreamEngineWaitLock();
                    for (ULONG deviceIndex = 0; deviceIndex < m_audioIsochronousEngine->GetNumOfInputDevices(); deviceIndex++)
                    {
                        if ((m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetCurrentState() == AcxStreamStateRun))
                        {
                            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - buffer index %u, transfer object %p", bufIndex, m_inputBuffers[bufIndex].TransferObject);
                            m_audioIsochronousEngine->GetRtPacketObject()->CopyToRtPacketFromInputData(
                                deviceIndex,
                                m_inputBuffers[bufIndex].Buffer + m_inputBuffers[bufIndex].Offset,
                                m_inputBuffers[bufIndex].Length,
                                m_inputBuffers[bufIndex].TotalProcessedBytesSoFar,
                                m_inputBuffers[bufIndex].TransferObject ? m_inputBuffers[bufIndex].TransferObject->GetCaptureTime() : missingInput,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerSample /* ex: 3 */,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.ValidBitsPerSample /* ex: 24*/,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.UsbChannels
                            );
                        }
                    }
                    m_audioIsochronousEngine->ReleaseStreamEngineWaitLock();
                }
            }
        }
        ULONG bytesPerBlock = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - Out buffers count %u, ioStable 0x%x, outLoopExitReason %u", outBuffersCount, static_cast<int>(streamStatus), static_cast<ULONG>(outLoopExitReason));

        if (hasOutputIsochronousInterface)
        {
            for (ULONG bufIndex = 0; bufIndex < outBuffersCount; ++bufIndex)
            {
                ULONG  transferSize = m_outputBuffers[bufIndex].Length;
                if (!transferSize)
                {
                    continue;
                }
                PUCHAR outBufferStart = m_outputBuffers[bufIndex].Buffer + m_outputBuffers[bufIndex].Offset;
                ULONG  outChannels = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels;
                ULONG  samples = transferSize / bytesPerBlock;

                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outputBuffers[%u] Irp, Packet, PacketID, TransferObject, Index, %u, %u, %u, %p, %u, %llu, %lld", bufIndex, m_outputBuffers[bufIndex].Irp, m_outputBuffers[bufIndex].Packet, m_outputBuffers[bufIndex].PacketId, m_outputBuffers[bufIndex].TransferObject, m_outputBuffers[bufIndex].TransferObject->GetIndex(), m_outputBuffers[bufIndex].TransferObject->GetQPCPosition(), (bufIndex == 0) ? 0LL : (LONGLONG)(m_outputBuffers[bufIndex].TransferObject->GetQPCPosition()) - (LONGLONG)(m_outputBuffers[bufIndex - 1].TransferObject->GetQPCPosition()));

                StreamObject::ClearOutputBuffer(m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat, outBufferStart, outChannels, bytesPerBlock, samples);
                if (streamStatus == c_ioSteady)
                {
                    if (handleAsioBuffer)
                    {
                        if (!NT_SUCCESS(m_audioIsochronousEngine->GetAsioBufferObject()->CopyFromAsioToOutputData(
                                outBufferStart,
                                transferSize,
                                bytesPerBlock,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerSample
                            )))
                        {
                            StreamObject::ClearOutputBuffer(m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat, outBufferStart, outChannels, bytesPerBlock, samples);
                        }
                    }

                    if (m_audioIsochronousEngine->GetRtPacketObject() != nullptr)
                    {
                        m_audioIsochronousEngine->AcquireStreamEngineWaitLock();
                        for (ULONG deviceIndex = 0; deviceIndex < m_audioIsochronousEngine->GetNumOfOutputDevices(); deviceIndex++)
                        {
                            if ((m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex)->GetCurrentState() == AcxStreamStateRun))
                            {
                                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - buffer index %u, transfer object %p", bufIndex, m_outputBuffers[bufIndex].TransferObject);
                                m_audioIsochronousEngine->GetRtPacketObject()->CopyFromRtPacketToOutputData(
                                    deviceIndex,
                                    outBufferStart,
                                    transferSize,
                                    m_outputBuffers[bufIndex].TotalProcessedBytesSoFar,
                                    m_outputBuffers[bufIndex].TransferObject,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerSample /* ex: 3 */,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.ValidBitsPerSample /* ex: 24*/,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels
                                );
                            }
                        }
                        m_audioIsochronousEngine->ReleaseStreamEngineWaitLock();
                    }
                }
            }
        }
        if ((m_audioIsochronousEngine->GetAsioBufferObject() != nullptr) && m_audioIsochronousEngine->GetAsioBufferObject()->IsRecBufferReady())
        {
            if (m_audioIsochronousEngine->GetAsioBufferObject()->EvaluatePositionAndNotifyIfNeeded(currentTimePCUs, lastAsioNotifyPCUs, asioNotifyCount, prevAsioMeasuredPeriodUs, outputReadyDelayUs, curAsioMeasuredPeriodUs, hasInputIsochronousInterface, hasOutputIsochronousInterface))
            {
                outputReadyDelayUs = 0;
                prevAsioMeasuredPeriodUs = curAsioMeasuredPeriodUs;
                lastAsioNotifyPCUs = currentTimePCUs;
                outputReadyInThisPeriod = false;
                ++asioNotifyCount;
            }
        }
        m_audioIsochronousEngine->ReleaseAsioWaitLock();
        if (inBuffersCount != 0 || outBuffersCount != 0)
        {
            if (m_bufferProcessed < 2)
            {
                ++(m_bufferProcessed);
            }
        }
        // LastBusTime = usbBusTimeCurrent;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
    return;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::MixingEngineThreadMainWithoutASIO(
    PDEVICE_CONTEXT deviceContext
)
{
    ULONGLONG       currentTimePCUs = 0ULL;
    ULONGLONG       currentTimePC = 0ULL;
    const ULONG     inputInterval = m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     outputInterval = m_audioIsochronousEngine->GetOutputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     inputPacketsPerMs = m_deviceContext->FramesPerMs >> (inputInterval - 1);
    const ULONG     outputPacketsPerMs = m_deviceContext->FramesPerMs >> (outputInterval - 1);
    const ULONG     inputPacketsPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * inputPacketsPerMs;
    const ULONG     outputPacketsPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * outputPacketsPerMs;
    const ULONG     numIrp = c_maxIrpNumber;
    bool            safetyOffsetApplied = false;
    ULONGLONG       lastInProcessedPCUs = 0ULL;
    LARGE_INTEGER   timerExpired = {0};
    LONGLONG        inBuffersTotalCount = 0ULL;
    LONGLONG        outBuffersTotalCount = 0ULL;
    const bool      hasInputIsochronousInterface = m_audioIsochronousEngine->HasInputIsochronousInterface();
    const bool      hasOutputIsochronousInterface = m_audioIsochronousEngine->HasOutputIsochronousInterface();

    PAGED_CODE();

    for (;;)
    {
        NTSTATUS wakeupReason = STATUS_SUCCESS;
        bool     isProcessIo = false;
        wakeupReason = Wait();

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "MaxingEngineThreadMain() WakeUp reason = %d", static_cast<int>(wakeupReason));

        // If the wakeup result is an error, exit.
        if (!NT_SUCCESS(wakeupReason) || (wakeupReason == STATUS_WAIT_0) || IsTerminateStream())
        {
            break;
        }

        if (!IsMixingEngineThreadReady())
        {
            continue;
        }

        // Get the current status of stream.
        StreamStatuses streamStatus = GetStreamStatuses(isProcessIo);

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "GetStreamStatuses() %s, %d", isProcessIo ? "true" : "false", static_cast<int>(streamStatus));

        // Updated valid wake-up count.
        // Since timerExpired and ThreadWakeup are initialized and updated at the same time, they will be made common.
        IncrementWakeUpCount();

        // Gets highly accurate current time based on KeQueryPerformanceCounter.
        currentTimePCUs = USBAudioAcxDriverStreamGetCurrentTimeUs(deviceContext, &currentTimePC);

        SaveWakeUpTimePCUs(currentTimePCUs);

        ULONG pcDiffUs = static_cast<ULONG>(GetWakeUpDiffPCUs());

        // Use WdfUsbTargetDeviceRetrieveCurrentFrameNumber() instead of USB_BUS_INTERFACE_USBDI_V1::QueryBusTime().
        // Use USB bus time for control
        ULONG usbBusTimeCurrent = GetCurrentFrame(deviceContext);

        // Guess USB bus time so that you can respond even if the obtained USB bus time is an abnormal value.
        ULONG usbBusTimeDiff = EstimateUSBBusTime(usbBusTimeCurrent, pcDiffUs);

        LONGLONG inCompletedPacket = 0LL;  // IN Number of packets that have been transferred isochronous
        LONGLONG outCompletedPacket = 0LL; // OUT Number of packets that have been transferred isochronous
        GetCompletedPacket(inCompletedPacket, outCompletedPacket);
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - in completed packet, out completed packet %llu, %lld", inCompletedPacket, outCompletedPacket);

        // Analyze and decide which packets to use.
        // The determined packet will be recorded in StreamObject::m_inputEstimatedPacket.
        DeterminePacket(inCompletedPacket, usbBusTimeDiff, inputPacketsPerIrp, inputPacketsPerMs);

        ULONG            inBuffersCount = 0;
        ULONG            outBuffersCount = 0;
        PacketLoopReason inLoopExitReason = PacketLoopReason::ContinueLoop;
        PacketLoopReason outLoopExitReason = PacketLoopReason::ContinueLoop;

        if (isProcessIo)
        {
            while (inBuffersCount < (inputPacketsPerIrp * numIrp))
            {
                ULONG inOffsetFrame = m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame;

                if (IsInputPacketAtEstimatedPosition(inOffsetFrame))
                {
                    // Processing position reaches current position prediction
                    inLoopExitReason = PacketLoopReason::ExitLoopPacketEstimateReached;
                    break;
                }

                if (!GetPacketBuffer(true, m_inputBuffers[inBuffersCount], inputPacketsPerIrp))
                {
                    inLoopExitReason = PacketLoopReason::ExitLoopPacketUnavailable;
                    break;
                }
                IncrementInputProcessedPacket();

                if (m_inputBuffers[inBuffersCount].Length > (m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MaxSamplesPerPacket * m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock))
                {
                    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "IN buffer %u packet size %u exceeded max", inBuffersCount, m_inputBuffers[inBuffersCount].Length);
                }
                ++inBuffersCount;
                ++inBuffersTotalCount;
            }
            ReportPacketLoopReason("IN loop", inLoopExitReason);

            while (outBuffersCount < (c_maxIrpNumber - 1) * outputPacketsPerIrp)
            {
                if (!safetyOffsetApplied)
                {
                    ULONGLONG outAdjustedBuffersCount = (outBuffersTotalCount << (outputInterval - 1));

                    ULONG safetyOffsetFrame = outputPacketsPerIrp + m_audioIsochronousEngine->GetUsbLatency().OutputOffsetFrame;
                    // The buffer has not yet been processed by this thread.
                    ULONG dpcOffset = outputPacketsPerIrp;

                    // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outAdjustedBuffersCount %llu, dpcOffset %lu, InputOffsetFrame %lu, safetyOffsetFrame %lu, %!bool!", outAdjustedBuffersCount, dpcOffset, m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame, safetyOffsetFrame, (outAdjustedBuffersCount >= (dpcOffset + m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame + safetyOffsetFrame)));

                    if (outAdjustedBuffersCount >= (dpcOffset + m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame + safetyOffsetFrame))
                    {
                        // Exit the loop after processing a safety offset
                        outLoopExitReason = PacketLoopReason::ExitLoopAfterSafetyOffset;
                        safetyOffsetApplied = true;
                        break;
                    }
                }
                else if (hasInputIsochronousInterface && hasOutputIsochronousInterface)
                {
                    // Perform the sync evaluation only when both input and output isochronous transfer interfaces are present.
                    ASSERT(inputInterval != 0);
                    ASSERT(outputInterval != 0);

                    ULONGLONG inAdjustedBuffersCount = inBuffersCount;
                    ULONGLONG outAdjustedBuffersCount = outBuffersCount;

                    if (inputInterval > outputInterval)
                    {
                        inAdjustedBuffersCount <<= (inputInterval - outputInterval);
                    }
                    else if (outputInterval > inputInterval)
                    {
                        outAdjustedBuffersCount <<= (outputInterval - inputInterval);
                    }

                    // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outputInterval %llu, inputInterval %llu, inAdjustedBuffersCount %llu, outAdjustedBuffersCount %llu", outputInterval, inputInterval, inAdjustedBuffersCount, outAdjustedBuffersCount);

                    if ((streamStatus != StreamStatuses::IoSteady) && (outAdjustedBuffersCount >= inAdjustedBuffersCount))
                    {
                        // If do not preceding processing of OUT, exit the loop when synchronized with IN.
                        outLoopExitReason = PacketLoopReason::ExitLoopAtInSync;
                        break;
                    }
                    else
                    {
                        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - out buffers total count %llu, in buffers total count %llu, ioStable 0x%x", outBuffersTotalCount, inBuffersTotalCount, toInt(streamStatus));
                    }
                }

                if (hasInputIsochronousInterface)
                {
                    // input enable
                    ULONG outLimit = (c_maxIrpNumber - 1) * outputPacketsPerIrp;
                    if (IsOutputPacketOverlapWithEstimatePosition(outLimit, inputInterval, outputInterval))
                    {
                        // Prevents OUT processing from going around once the buffer and reaching the currently processed position
                        outLoopExitReason = PacketLoopReason::ExitLoopToPreventOutOverlap;
                        break;
                    }
                }
                else
                {
                    // input disable
                    if (IsOutputPacketAtEstimatedPosition(inputInterval, outputInterval))
                    {
                        // Processing position reaches current position prediction
                        outLoopExitReason = PacketLoopReason::ExitLoopPacketEstimateReached;
                        break;
                    }
                }
                if (!GetPacketBuffer(false, m_outputBuffers[outBuffersCount], outputPacketsPerIrp))
                {
                    outLoopExitReason = PacketLoopReason::ExitLoopPacketUnavailable;
                    break;
                }
                IncrementOutputProcessedPacket();
                ++outBuffersCount;
                ++outBuffersTotalCount;
            }
            ReportPacketLoopReason("OUT loop", outLoopExitReason);
        }

        if (inBuffersCount == 0)
        {
            LONG inProcessPeriodUs = (LONG)(currentTimePCUs - lastInProcessedPCUs);
            if ((lastInProcessedPCUs != 0) && (inProcessPeriodUs > (LONG)(m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * numIrp + m_audioIsochronousEngine->GetAudioStreamPropertySet().InternalParameters.FirstPacketLatency) * 1000))
            {
                // If the IN has not been processed for a long period of time, perform a bus reset.
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Thread interval (%uus) exceeded IRP cycle time (%uus) on first buffer, last loop exit reason in %u, out %u.", inProcessPeriodUs, (m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * numIrp) * 1000, static_cast<ULONG>(inLoopExitReason), static_cast<ULONG>(outLoopExitReason));
                // RecoverTransferError(StreamObject->DeviceObject, StreamObject);
                break;
            }
            if ((GetStreamStatuses() != c_ioStreaming) ||
                (m_inputTransferObject[0]->GetLockDelayCount() != 0) ||
                (m_outputTransferObject[0]->GetLockDelayCount() != 0))
            {
                lastInProcessedPCUs = currentTimePCUs;
            }
        }
        else
        {
            lastInProcessedPCUs = currentTimePCUs;
        }

        if ((streamStatus == c_ioSteady) && safetyOffsetApplied && hasInputIsochronousInterface && hasOutputIsochronousInterface)
        {
            CheckOutputLead(inputInterval, outputInterval);
        }

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - In buffers count %u, ioStable 0x%x, inLoopExitReason %u", inBuffersCount, static_cast<ULONG>(streamStatus), static_cast<ULONG>(inLoopExitReason));
        if ((streamStatus == c_ioSteady) && hasInputIsochronousInterface)
        {
            for (ULONG bufIndex = 0; bufIndex < inBuffersCount; ++bufIndex)
            {
                if (!m_inputBuffers[bufIndex].Length)
                {
                    continue;
                }
                if (m_audioIsochronousEngine->GetRtPacketObject() != nullptr)
                {
                    m_audioIsochronousEngine->AcquireStreamEngineWaitLock();
                    for (ULONG deviceIndex = 0; deviceIndex < m_audioIsochronousEngine->GetNumOfInputDevices(); deviceIndex++)
                    {
                        if ((m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetCurrentState() == AcxStreamStateRun))
                        {
                            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - buffer index %u, transfer object %p", bufIndex, m_inputBuffers[bufIndex].TransferObject);
                            m_audioIsochronousEngine->GetRtPacketObject()->CopyToRtPacketFromInputData(
                                deviceIndex,
                                m_inputBuffers[bufIndex].Buffer + m_inputBuffers[bufIndex].Offset,
                                m_inputBuffers[bufIndex].Length,
                                m_inputBuffers[bufIndex].TotalProcessedBytesSoFar,
                                m_inputBuffers[bufIndex].TransferObject->GetCaptureTime(),
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerSample /* ex: 3 */,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.ValidBitsPerSample /* ex: 24*/,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.UsbChannels
                            );
                        }
                    }
                    m_audioIsochronousEngine->ReleaseStreamEngineWaitLock();
                }
            }
        }
        ULONG bytesPerBlock = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - Out buffers count %u, ioStable 0x%x, outLoopExitReason %u", outBuffersCount, static_cast<int>(streamStatus), static_cast<ULONG>(outLoopExitReason));

        if (hasOutputIsochronousInterface)
        {
            for (ULONG bufIndex = 0; bufIndex < outBuffersCount; ++bufIndex)
            {
                ULONG  transferSize = m_outputBuffers[bufIndex].Length;
                if (!transferSize)
                {
                    continue;
                }
                PUCHAR outBufferStart = m_outputBuffers[bufIndex].Buffer + m_outputBuffers[bufIndex].Offset;
                ULONG  outChannels = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels;
                ULONG  samples = transferSize / bytesPerBlock;

                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outputBuffers[%u] Irp, Packet, PacketID, TransferObject, Index, %u, %u, %u, %p, %u, %llu, %lld", bufIndex, m_outputBuffers[bufIndex].Irp, m_outputBuffers[bufIndex].Packet, m_outputBuffers[bufIndex].PacketId, m_outputBuffers[bufIndex].TransferObject, m_outputBuffers[bufIndex].TransferObject->GetIndex(), m_outputBuffers[bufIndex].TransferObject->GetQPCPosition(), (bufIndex == 0) ? 0LL : (LONGLONG)(m_outputBuffers[bufIndex].TransferObject->GetQPCPosition()) - (LONGLONG)(m_outputBuffers[bufIndex - 1].TransferObject->GetQPCPosition()));

                StreamObject::ClearOutputBuffer(m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat, outBufferStart, outChannels, bytesPerBlock, samples);
                if (streamStatus == c_ioSteady)
                {
                    if (m_audioIsochronousEngine->GetRtPacketObject() != nullptr)
                    {
                        m_audioIsochronousEngine->AcquireStreamEngineWaitLock();
                        for (ULONG deviceIndex = 0; deviceIndex < m_audioIsochronousEngine->GetNumOfOutputDevices(); deviceIndex++)
                        {
                            if ((m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex)->GetCurrentState() == AcxStreamStateRun))
                            {
                                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - buffer index %u, transfer object %p", bufIndex, m_outputBuffers[bufIndex].TransferObject);
                                m_audioIsochronousEngine->GetRtPacketObject()->CopyFromRtPacketToOutputData(
                                    deviceIndex,
                                    outBufferStart,
                                    transferSize,
                                    m_outputBuffers[bufIndex].TotalProcessedBytesSoFar,
                                    m_outputBuffers[bufIndex].TransferObject,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerSample /* ex: 3 */,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.ValidBitsPerSample /* ex: 24*/,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels
                                );
                            }
                        }
                        m_audioIsochronousEngine->ReleaseStreamEngineWaitLock();
                    }
                }
            }
        }
        if (inBuffersCount != 0 || outBuffersCount != 0)
        {
            if (m_bufferProcessed < 2)
            {
                ++(m_bufferProcessed);
            }
        }
        // LastBusTime = usbBusTimeCurrent;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
    return;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::MixingEngineInputThreadMainWithoutASIO(
    PDEVICE_CONTEXT deviceContext
)
{
    ULONGLONG       currentTimePCUs = 0ULL;
    ULONGLONG       currentTimePC = 0ULL;
    const ULONG     inputInterval = m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     inputPacketsPerMs = m_deviceContext->FramesPerMs >> (inputInterval - 1);
    const ULONG     inputPacketsPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * inputPacketsPerMs;
    const ULONG     numIrp = c_maxIrpNumber;
    ULONGLONG       lastInProcessedPCUs = 0ULL;
    LARGE_INTEGER   timerExpired = {0};
    LONGLONG        inBuffersTotalCount = 0ULL;
    const bool      hasInputIsochronousInterface = m_audioIsochronousEngine->HasInputIsochronousInterface();

    PAGED_CODE();

    for (;;)
    {
        NTSTATUS wakeupReason = STATUS_SUCCESS;
        bool     isProcessIo = false;
        wakeupReason = Wait();

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "MaxingEngineThreadMain() WakeUp reason = %d", static_cast<int>(wakeupReason));

        // If the wakeup result is an error, exit.
        if (!NT_SUCCESS(wakeupReason) || (wakeupReason == STATUS_WAIT_0) || IsTerminateStream())
        {
            break;
        }

        if (!IsMixingEngineThreadReady())
        {
            continue;
        }

        // Get the current status of stream.
        StreamStatuses streamStatus = GetStreamStatuses(isProcessIo);

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "GetStreamStatuses() %s, %d", isProcessIo ? "true" : "false", static_cast<int>(streamStatus));

        // Updated valid wake-up count.
        // Since timerExpired and ThreadWakeup are initialized and updated at the same time, they will be made common.
        IncrementWakeUpCount();

        // Gets highly accurate current time based on KeQueryPerformanceCounter.
        currentTimePCUs = USBAudioAcxDriverStreamGetCurrentTimeUs(deviceContext, &currentTimePC);

        SaveWakeUpTimePCUs(currentTimePCUs);

        ULONG pcDiffUs = static_cast<ULONG>(GetWakeUpDiffPCUs());

        // Use WdfUsbTargetDeviceRetrieveCurrentFrameNumber() instead of USB_BUS_INTERFACE_USBDI_V1::QueryBusTime().
        // Use USB bus time for control
        ULONG usbBusTimeCurrent = GetCurrentFrame(deviceContext);

        // Guess USB bus time so that you can respond even if the obtained USB bus time is an abnormal value.
        ULONG usbBusTimeDiff = EstimateUSBBusTime(usbBusTimeCurrent, pcDiffUs);

        LONGLONG inCompletedPacket = 0LL; // IN Number of packets that have been transferred isochronous
        GetCompletedPacket(true, inCompletedPacket);
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - in completed packet %llu", inCompletedPacket);

        // Analyze and decide which packets to use.
        // The determined packet will be recorded in StreamObject::m_inputEstimatedPacket.
        DeterminePacket(inCompletedPacket, usbBusTimeDiff, inputPacketsPerIrp, inputPacketsPerMs);

        ULONG            inBuffersCount = 0;
        PacketLoopReason inLoopExitReason = PacketLoopReason::ContinueLoop;

        if (isProcessIo)
        {
            while (inBuffersCount < (inputPacketsPerIrp * numIrp))
            {
                ULONG inOffsetFrame = m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame;

                if (IsInputPacketAtEstimatedPosition(inOffsetFrame))
                {
                    // Processing position reaches current position prediction
                    inLoopExitReason = PacketLoopReason::ExitLoopPacketEstimateReached;
                    break;
                }

                if (!GetPacketBuffer(true, m_inputBuffers[inBuffersCount], inputPacketsPerIrp))
                {
                    inLoopExitReason = PacketLoopReason::ExitLoopPacketUnavailable;
                    break;
                }
                IncrementInputProcessedPacket();

                if (m_inputBuffers[inBuffersCount].Length > (m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MaxSamplesPerPacket * m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock))
                {
                    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "IN buffer %u packet size %u exceeded max", inBuffersCount, m_inputBuffers[inBuffersCount].Length);
                }
                ++inBuffersCount;
                ++inBuffersTotalCount;
            }
            ReportPacketLoopReason("IN loop", inLoopExitReason);
        }

        if (inBuffersCount == 0)
        {
            LONG inProcessPeriodUs = (LONG)(currentTimePCUs - lastInProcessedPCUs);
            if ((lastInProcessedPCUs != 0) && (inProcessPeriodUs > (LONG)(m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * numIrp + m_audioIsochronousEngine->GetAudioStreamPropertySet().InternalParameters.FirstPacketLatency) * 1000))
            {
                // If the IN has not been processed for a long period of time, perform a bus reset.
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Thread interval (%uus) exceeded IRP cycle time (%uus) on first buffer, last loop exit reason in %u.", inProcessPeriodUs, (m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * numIrp) * 1000, static_cast<ULONG>(inLoopExitReason));
                // RecoverTransferError(StreamObject->DeviceObject, StreamObject);
                break;
            }
            if ((GetStreamStatuses() != c_ioStreaming) ||
                (m_inputTransferObject[0]->GetLockDelayCount() != 0))
            {
                lastInProcessedPCUs = currentTimePCUs;
            }
        }
        else
        {
            lastInProcessedPCUs = currentTimePCUs;
        }

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - In buffers count %u, ioStable 0x%x, inLoopExitReason %u", inBuffersCount, static_cast<ULONG>(streamStatus), static_cast<ULONG>(inLoopExitReason));
        if ((streamStatus == c_ioSteady) && hasInputIsochronousInterface)
        {
            for (ULONG bufIndex = 0; bufIndex < inBuffersCount; ++bufIndex)
            {
                if (!m_inputBuffers[bufIndex].Length)
                {
                    continue;
                }
                if (m_audioIsochronousEngine->GetRtPacketObject() != nullptr)
                {
                    m_audioIsochronousEngine->AcquireStreamEngineWaitLock();
                    for (ULONG deviceIndex = 0; deviceIndex < m_audioIsochronousEngine->GetNumOfInputDevices(); deviceIndex++)
                    {
                        if ((m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetCurrentState() == AcxStreamStateRun))
                        {
                            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - buffer index %u, transfer object %p", bufIndex, m_inputBuffers[bufIndex].TransferObject);
                            m_audioIsochronousEngine->GetRtPacketObject()->CopyToRtPacketFromInputData(
                                deviceIndex,
                                m_inputBuffers[bufIndex].Buffer + m_inputBuffers[bufIndex].Offset,
                                m_inputBuffers[bufIndex].Length,
                                m_inputBuffers[bufIndex].TotalProcessedBytesSoFar,
                                m_inputBuffers[bufIndex].TransferObject->GetCaptureTime(),
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerSample /* ex: 3 */,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.ValidBitsPerSample /* ex: 24*/,
                                m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.UsbChannels
                            );
                        }
                    }
                    m_audioIsochronousEngine->ReleaseStreamEngineWaitLock();
                }
            }
        }

        if (inBuffersCount != 0)
        {
            if (m_bufferProcessed < 2)
            {
                ++(m_bufferProcessed);
            }
        }
        // LastBusTime = usbBusTimeCurrent;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
    return;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void StreamObject::MixingEngineOutputThreadMainWithoutASIO(
    PDEVICE_CONTEXT deviceContext
)
{
    ULONGLONG       currentTimePCUs = 0ULL;
    ULONGLONG       currentTimePC = 0ULL;
    const ULONG     inputInterval = m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     outputInterval = m_audioIsochronousEngine->GetOutputInterfaceAndPipe().PipeInfo.Interval;
    const ULONG     outputPacketsPerMs = m_deviceContext->FramesPerMs >> (outputInterval - 1);
    const ULONG     outputPacketsPerIrp = m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp * outputPacketsPerMs;
    bool            safetyOffsetApplied = false;
    ULONGLONG       lastInProcessedPCUs = 0ULL;
    LARGE_INTEGER   timerExpired = {0};
    LONGLONG        outBuffersTotalCount = 0ULL;
    const bool      hasOutputIsochronousInterface = m_audioIsochronousEngine->HasOutputIsochronousInterface();

    PAGED_CODE();

    for (;;)
    {
        NTSTATUS wakeupReason = STATUS_SUCCESS;
        bool     isProcessIo = false;
        wakeupReason = Wait();

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "MaxingEngineThreadMain() WakeUp reason = %d", static_cast<int>(wakeupReason));

        // If the wakeup result is an error, exit.
        if (!NT_SUCCESS(wakeupReason) || (wakeupReason == STATUS_WAIT_0) || IsTerminateStream())
        {
            break;
        }

        // Get the current status of stream.
        StreamStatuses streamStatus = GetStreamStatuses(isProcessIo);

        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "GetStreamStatuses() %s, %d", isProcessIo ? "true" : "false", static_cast<int>(streamStatus));

        // Updated valid wake-up count.
        // Since timerExpired and ThreadWakeup are initialized and updated at the same time, they will be made common.
        IncrementWakeUpCount();

        // Gets highly accurate current time based on KeQueryPerformanceCounter.
        currentTimePCUs = USBAudioAcxDriverStreamGetCurrentTimeUs(deviceContext, &currentTimePC);

        SaveWakeUpTimePCUs(currentTimePCUs);

        ULONG pcDiffUs = static_cast<ULONG>(GetWakeUpDiffPCUs());

        // Use WdfUsbTargetDeviceRetrieveCurrentFrameNumber() instead of USB_BUS_INTERFACE_USBDI_V1::QueryBusTime().
        // Use USB bus time for control
        ULONG usbBusTimeCurrent = GetCurrentFrame(deviceContext);

        // Guess USB bus time so that you can respond even if the obtained USB bus time is an abnormal value.
        ULONG usbBusTimeDiff = EstimateUSBBusTime(usbBusTimeCurrent, pcDiffUs);

        LONGLONG inCompletedPacket = 0LL;  // IN Number of packets that have been transferred isochronous
        LONGLONG outCompletedPacket = 0LL; // OUT Number of packets that have been transferred isochronous
        GetCompletedPacket(inCompletedPacket, outCompletedPacket);
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - in completed packet, out completed packet %llu, %lld", inCompletedPacket, outCompletedPacket);

        // Analyze and decide which packets to use.
        // The determined packet will be recorded in StreamObject::m_inputEstimatedPacket.
        DeterminePacket(inCompletedPacket, usbBusTimeDiff, outputPacketsPerIrp, outputPacketsPerMs);

        ULONG            outBuffersCount = 0;
        PacketLoopReason outLoopExitReason = PacketLoopReason::ContinueLoop;

        if (isProcessIo)
        {
            while (outBuffersCount < (c_maxIrpNumber - 1) * outputPacketsPerIrp)
            {
                if (!safetyOffsetApplied)
                {
                    ULONGLONG outAdjustedBuffersCount = (outBuffersTotalCount << (outputInterval - 1));

                    ULONG safetyOffsetFrame = outputPacketsPerIrp + m_audioIsochronousEngine->GetUsbLatency().OutputOffsetFrame;
                    // The buffer has not yet been processed by this thread.
                    ULONG dpcOffset = outputPacketsPerIrp;

                    // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outAdjustedBuffersCount %llu, dpcOffset %lu, InputOffsetFrame %lu, safetyOffsetFrame %lu, %!bool!", outAdjustedBuffersCount, dpcOffset, m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame, safetyOffsetFrame, (outAdjustedBuffersCount >= (dpcOffset + m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame + safetyOffsetFrame)));

                    if (outAdjustedBuffersCount >= (dpcOffset + m_audioIsochronousEngine->GetUsbLatency().InputOffsetFrame + safetyOffsetFrame))
                    {
                        // Exit the loop after processing a safety offset
                        outLoopExitReason = PacketLoopReason::ExitLoopAfterSafetyOffset;
                        safetyOffsetApplied = true;
                        break;
                    }
                }
                {
                    // input disable
                    if (IsOutputPacketAtEstimatedPosition(inputInterval, outputInterval))
                    {
                        // Processing position reaches current position prediction
                        outLoopExitReason = PacketLoopReason::ExitLoopPacketEstimateReached;
                        break;
                    }
                }
                if (!GetPacketBuffer(false, m_outputBuffers[outBuffersCount], outputPacketsPerIrp))
                {
                    outLoopExitReason = PacketLoopReason::ExitLoopPacketUnavailable;
                    break;
                }
                IncrementOutputProcessedPacket();
                ++outBuffersCount;
                ++outBuffersTotalCount;
            }
            ReportPacketLoopReason("OUT loop", outLoopExitReason);
        }

        {
            lastInProcessedPCUs = currentTimePCUs;
        }

        ULONG bytesPerBlock = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - Out buffers count %u, ioStable 0x%x, outLoopExitReason %u", outBuffersCount, static_cast<int>(streamStatus), static_cast<ULONG>(outLoopExitReason));

        if (hasOutputIsochronousInterface)
        {
            for (ULONG bufIndex = 0; bufIndex < outBuffersCount; ++bufIndex)
            {
                ULONG  transferSize = m_outputBuffers[bufIndex].Length;
                if (!transferSize)
                {
                    continue;
                }
                PUCHAR outBufferStart = m_outputBuffers[bufIndex].Buffer + m_outputBuffers[bufIndex].Offset;
                ULONG  outChannels = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels;
                ULONG  samples = transferSize / bytesPerBlock;

                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - outputBuffers[%u] Irp, Packet, PacketID, TransferObject, Index, %u, %u, %u, %p, %u, %llu, %lld", bufIndex, m_outputBuffers[bufIndex].Irp, m_outputBuffers[bufIndex].Packet, m_outputBuffers[bufIndex].PacketId, m_outputBuffers[bufIndex].TransferObject, m_outputBuffers[bufIndex].TransferObject->GetIndex(), m_outputBuffers[bufIndex].TransferObject->GetQPCPosition(), (bufIndex == 0) ? 0LL : (LONGLONG)(m_outputBuffers[bufIndex].TransferObject->GetQPCPosition()) - (LONGLONG)(m_outputBuffers[bufIndex - 1].TransferObject->GetQPCPosition()));

                StreamObject::ClearOutputBuffer(m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat, outBufferStart, outChannels, bytesPerBlock, samples);
                if (streamStatus == c_ioSteady)
                {
                    if (m_audioIsochronousEngine->GetRtPacketObject() != nullptr)
                    {
                        m_audioIsochronousEngine->AcquireStreamEngineWaitLock();
                        for (ULONG deviceIndex = 0; deviceIndex < m_audioIsochronousEngine->GetNumOfOutputDevices(); deviceIndex++)
                        {
                            if ((m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex)->GetCurrentState() == AcxStreamStateRun))
                            {
                                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - buffer index %u, transfer object %p", bufIndex, m_outputBuffers[bufIndex].TransferObject);
                                m_audioIsochronousEngine->GetRtPacketObject()->CopyFromRtPacketToOutputData(
                                    deviceIndex,
                                    outBufferStart,
                                    transferSize,
                                    m_outputBuffers[bufIndex].TotalProcessedBytesSoFar,
                                    m_outputBuffers[bufIndex].TransferObject,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerSample /* ex: 3 */,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.ValidBitsPerSample /* ex: 24*/,
                                    m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels
                                );
                            }
                        }
                        m_audioIsochronousEngine->ReleaseStreamEngineWaitLock();
                    }
                }
            }
        }
        if (outBuffersCount != 0)
        {
            if (m_bufferProcessed < 2)
            {
                ++(m_bufferProcessed);
            }
        }
        // LastBusTime = usbBusTimeCurrent;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
    return;
}
