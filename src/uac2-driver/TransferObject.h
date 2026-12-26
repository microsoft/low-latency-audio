// Copyright (c) Yamaha Corporation.
// Licensed under the MIT License
// ============================================================================
// This is part of the Microsoft Low-Latency Audio driver project.
// Further information: https://aka.ms/asio
// ============================================================================

/*++

Module Name:

    TransferObject.h

Abstract:

    Define a class to manage a single USB transfer.

Environment:

    Kernel-mode Driver Framework

--*/

#ifndef _TRANSFEROBJECT_H_
#define _TRANSFEROBJECT_H_

#include "IsoPacketCursor.h"

class RtPacketObject;
class AudioIsochronousEngine;

enum class RequestState
{
    Idle,
    Sending,
    InFlight,
    Cancelling
};

constexpr LONG toLONG(RequestState requestState)
{
    return static_cast<LONG>(requestState);
}

class TransferObject
{
  public:
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    TransferObject(
        _In_ PDEVICE_CONTEXT          deviceContext,
        _In_ AudioIsochronousEngine * audioIsochronousEngine,
        _In_ StreamObject *           streamObject,
        _In_ LONG                     index,
        _In_ IsoDirection             direction
    );

    virtual __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ~TransferObject();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    LONG AddRef();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    LONG Release();

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    AttachDataBuffer(
        _In_ PUCHAR dataBuffer,
        _In_ ULONG  dataBufferSize,
        _In_ ULONG  numIsoPackets,
        _In_ ULONG  isoPacketSize,
        _In_ ULONG  maxXferSize
    );

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    Reset();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    SetUrbIsochronousParametersInput(
        _In_ ULONG                          startFrame,
        _In_ WDFUSBPIPE                     pipe,
        _In_ bool                           asap,
        _In_ EVT_WDF_OBJECT_CONTEXT_CLEANUP requestContextCleanup
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    SetUrbIsochronousParametersOutput(
        _In_ ULONG                          startFrame,
        _In_ WDFUSBPIPE                     pipe,
        _In_ bool                           asap,
        _In_ bool                           clearOutput,
        _In_ EVT_WDF_OBJECT_CONTEXT_CLEANUP requestContextCleanup
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    SetUrbIsochronousParametersFeedback(
        _In_ ULONG                          startFrame,
        _In_ WDFUSBPIPE                     pipe,
        _In_ bool                           asap,
        _In_ EVT_WDF_OBJECT_CONTEXT_CLEANUP requestContextCleanup
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    FreeRequest();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void DumpUrbPacket(
        _In_ LPCSTR Label
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    SendIsochronousRequest(
        _In_ IsoDirection                       direction,
        _In_ PFN_WDF_REQUEST_COMPLETION_ROUTINE completionRoutine
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    CancelRequest();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void SetCompletionTime(
        _In_ ULONGLONG qpcPosition,
        _In_ ULONGLONG periodQPCPosition
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    USBD_STATUS
    GetUSBDStatus();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG
    GetStartFrame();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    NTSTATUS
    UpdateTransferredBytesInThisIrp(
        _Out_ ULONG &       transferredBytesInThisIrp,
        _Inout_opt_ ULONG * invalidPacket
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    IsoCaptureTime RecordIsoPacketLength();

    const IsoCaptureTime & GetCaptureTime() const
    {
        return m_captureBuffers.MixerTime();
    }

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    bool IsEmptyInputUrb();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG ReplaceLostInputPackets(
        _In_ bool replaceAll
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG GetFeedbackSum(
        _Out_ ULONG & validFeedback
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void UpdatePositionsIn(
        _In_ ULONG transferredSamplesInThisIrp
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void CompensateNonFeedbackOutput(
        _In_ ULONG transferredSamplesInThisIrp
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void SetPresendSamples(
        _In_ ULONG presendSamples
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void SetFeedbackSamples(
        _In_ ULONG feedbackSamples
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG GetFeedbackSamples();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    IsoDirection
    GetDirection();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    LONG
    GetIndex();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG
    GetNumPackets();

    __drv_maxIRQL(PASSIVE_LEVEL)
    NONPAGED_CODE_SEG
    PUCHAR
    GetDataBuffer();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG GetTransferredBytesInThisIrp();

    __drv_maxIRQL(PASSIVE_LEVEL)
    NONPAGED_CODE_SEG
    _Success_(return)
    bool GetRecordedIsoPacket(
        _In_ ULONG      isoPacket,
        _In_ LONGLONG   generation,
        _In_ LONGLONG   mixerWake,
        _Out_ PUCHAR &  buffer,
        _Out_ ULONG &   length,
        _Out_ ULONG &   processedBytes
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG GetNumberOfPacketsInThisIrp();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG GetStartFrameInThisIrp();

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    ULONGLONG GetQPCPosition();

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    ULONGLONG GetPeriodQPCPosition();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONGLONG CalculateEstimatedQPCPosition(
        _In_ ULONG bytesCopiedUpToBoundary
    );

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    void SetLockDelayCount(
        _In_ ULONG lockDelayCount
    );

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    ULONG GetLockDelayCount();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    bool DecrementLockDelayCount();

    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void DebugReport();

    static __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    TransferObject * Create(
        _In_ PDEVICE_CONTEXT          deviceContext,
        _In_ AudioIsochronousEngine * audioIsochronousEngine,
        _In_ StreamObject *           streamObject,
        _In_ LONG                     index,
        _In_ IsoDirection             direction
    );

  private:
    __drv_maxIRQL(DISPATCH_LEVEL)
    NONPAGED_CODE_SEG
    void Free();

    static __drv_maxIRQL(PASSIVE_LEVEL)
    NONPAGED_CODE_SEG
    EVT_WDF_WORKITEM EvtWorkItemFunction;

    const PDEVICE_CONTEXT    m_deviceContext;
    AudioIsochronousEngine * m_audioIsochronousEngine{nullptr};
    StreamObject *           m_streamObject{nullptr};
    const LONG               m_index;
    const IsoDirection       m_direction;
    bool                     m_isCompleted{true};
    PURB                     m_urb{nullptr};
    WDFMEMORY                m_urbMemory{nullptr};
    WDFREQUEST               m_request{nullptr};
    LONG                     m_requestState{toLONG(RequestState::Idle)};
    IsoCaptureBuffers        m_captureBuffers;
    PMDL                     m_dataBufferMdls[IsoCaptureBuffers::Count]{};
    PUCHAR                   m_dataBuffer{nullptr};
    ULONG                    m_numIsoPackets{0}; // Number of IsoPackets in the URB
    ULONG                    m_isoPacketSize{0}; // Interval per Offset of IsoPacket within the URB, for input
    ULONG                    m_maxXferSize{0};   // Buffer size used for transfer in the URB
    ULONG                    m_feedbackSamples{0};
    ULONG                    m_feedbackRemainder{0};
    ULONG                    m_presendSamples{0};
    ULONG                    m_totalBytesProcessed{0};
    ULONG                    m_transferredBytesInThisIrp{0};
    ULONG                    m_errorPacketCount{0};
    LONG                     m_asyncPacketsCount{0};
    LONG                     m_syncPacketsCount{0};
    ULONG                    m_lockDelayCount{0};
    LONGLONG                 m_packetGeneration{0};
    PUCHAR                   m_isoPacketBuffer[UAC_MAX_CLASSIC_FRAMES_PER_IRP * UAC_MAX_FRAMES_PER_MS]{0};
    ULONG                    m_isoPacketLength[UAC_MAX_CLASSIC_FRAMES_PER_IRP * UAC_MAX_FRAMES_PER_MS]{0};
    ULONG                    m_totalProcessedBytesSoFar[UAC_MAX_CLASSIC_FRAMES_PER_IRP * UAC_MAX_FRAMES_PER_MS]{0};
    WDFSPINLOCK              m_spinLock{nullptr};                // Lock order: m_spinLock -> DEVICE_CONTEXT::IsochronousRequestSpinLock. Never acquire in reverse.
    WDFSPINLOCK              m_releaseWorkItemSpinLock{nullptr}; // Protects WORK_ITEM_CONTEXT. Always acquired alone.
    WDFWORKITEM              m_releaseWorkItem{nullptr};
    ULONGLONG                m_qpcPosition{0ULL};                // Time when the URB was processed (query performance counter value)
    ULONGLONG                m_periodQPCPosition{0ULL};          // Interval between the time the previous URB was processed and the time this URB was processed; 0 for the first URB (query performance counter value)
    LONG                     m_referenceCounter{0};
};

#endif
