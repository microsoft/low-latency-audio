// Copyright (c) Yamaha Corporation.
// Licensed under the MIT License
// ============================================================================
// This is part of the Microsoft Low-Latency Audio driver project.
// Further information: https://aka.ms/asio
// ============================================================================

/*++

Module Name:

    TransferObject.cpp

Abstract:

    Implement a class to manage a single USB transfer.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "Device.h"
#include "Public.h"
#include "Common.h"
#include "USBAudio.h"
#include "TransferObject.h"
#include "StreamObject.h"
#include "AudioIsochronousEngine.h"

#ifndef __INTELLISENSE__
#include "TransferObject.tmh"
#endif

_Use_decl_annotations_
PAGED_CODE_SEG
TransferObject * TransferObject::Create(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine,
    StreamObject *           streamObject,
    LONG                     index,
    IsoDirection             direction
)
{
    PAGED_CODE();

    TransferObject * transferObject = new (POOL_FLAG_NON_PAGED, DRIVER_TAG) TransferObject(deviceContext, audioIsochronousEngine, streamObject, index, direction);

    if ((transferObject != nullptr) && ((transferObject->m_spinLock == nullptr) || (transferObject->m_releaseWorkItem == nullptr) || (transferObject->m_releaseWorkItemSpinLock == nullptr)))
    {
        delete transferObject;
        transferObject = nullptr;
    }

    return transferObject;
}

_Use_decl_annotations_
PAGED_CODE_SEG
TransferObject::TransferObject(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine,
    StreamObject *           streamObject,
    LONG                     index,
    IsoDirection             direction
)
    : m_deviceContext(deviceContext), m_audioIsochronousEngine(audioIsochronousEngine), m_streamObject(streamObject), m_index(index), m_direction(direction)
{
    NTSTATUS              status = STATUS_SUCCESS;
    WDF_OBJECT_ATTRIBUTES attributes;

    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    AddRef();

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

    attributes.ParentObject = m_deviceContext->Device;
    status = WdfSpinLockCreate(&attributes, &m_spinLock);
    ASSERT(NT_SUCCESS(status));
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfSpinLockCreate failed %!STATUS!", status);
        m_spinLock = nullptr;
        return;
    }

    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, EvtWorkItemFunction);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WORK_ITEM_CONTEXT);

    attributes.ParentObject = m_deviceContext->Device;
    status = WdfWorkItemCreate(&workItemConfig, &attributes, &m_releaseWorkItem);

    ASSERT(NT_SUCCESS(status));
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfWorkItemCreate failed %!STATUS!", status);
        m_releaseWorkItem = nullptr;
        return;
    }

    PWORK_ITEM_CONTEXT workItemContext = GetWorkItemContext(m_releaseWorkItem);
    ASSERT(workItemContext != nullptr);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = m_releaseWorkItem;
    status = WdfSpinLockCreate(&attributes, &m_releaseWorkItemSpinLock);

    workItemContext->SpinLock = m_releaseWorkItemSpinLock;

    ASSERT(NT_SUCCESS(status));
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfSpinLockCreate failed %!STATUS!", status);
        workItemContext->SpinLock = m_releaseWorkItemSpinLock = nullptr;
        return;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
TransferObject::~TransferObject()
{
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    ASSERT(InterlockedCompareExchange(&m_requestState, 0, 0) == toLONG(RequestState::Idle));

    Free();

    if (m_releaseWorkItem != nullptr)
    {
        WdfObjectDelete(m_releaseWorkItem);
        m_releaseWorkItem = nullptr;
    }

    if (m_spinLock != nullptr)
    {
        WdfSpinLockAcquire(m_spinLock);
    }
    if (m_request != nullptr)
    {
        WdfObjectDelete(m_request);
        m_request = nullptr;
    }
    if (m_spinLock != nullptr)
    {
        WdfSpinLockRelease(m_spinLock);
        WdfObjectDelete(m_spinLock);
        m_spinLock = nullptr;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

NONPAGED_CODE_SEG
_Use_decl_annotations_
LONG TransferObject::AddRef(
)
{
    return InterlockedIncrement(&m_referenceCounter);
}

NONPAGED_CODE_SEG
_Use_decl_annotations_
LONG TransferObject::Release(
)
{
    LONG counter = InterlockedDecrement(&m_referenceCounter);
    if (counter == 0)
    {
        delete this;
    }
    return counter;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
TransferObject::AttachDataBuffer(
    PUCHAR dataBuffer,
    ULONG  numIsoPackets, // Number of packets in IsoPacket within the URB.
    ULONG  isoPacketSize, // Interval per offset of IsoPacket within the URB, for receive operations.
    ULONG  maxXferSize    // Size of the buffer used for transfer in the URB.
)
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    //
    // This must be called immediately after the object is created.
    //
    ASSERT((m_urbMemory == nullptr) && (m_dataBufferMdl == nullptr));
    ASSERT((m_numIsoPackets == 0) && (m_isoPacketSize == 0) && (m_maxXferSize == 0));

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, m_index = %u, numIsoPackets = %u, isoPacketSize = %u, maxXferSize = %u", m_index, numIsoPackets, isoPacketSize, maxXferSize);

    IF_TRUE_ACTION_JUMP(numIsoPackets == 0, status = STATUS_INVALID_PARAMETER, AttachDataBuffer_Exit);
    IF_TRUE_ACTION_JUMP(numIsoPackets > ARRAYSIZE(m_isoPacketBuffer), status = STATUS_INVALID_PARAMETER, AttachDataBuffer_Exit);
    IF_TRUE_ACTION_JUMP(isoPacketSize == 0, status = STATUS_INVALID_PARAMETER, AttachDataBuffer_Exit);
    IF_TRUE_ACTION_JUMP(maxXferSize == 0, status = STATUS_INVALID_PARAMETER, AttachDataBuffer_Exit);

    m_dataBuffer = dataBuffer;
    m_numIsoPackets = numIsoPackets;
    m_isoPacketSize = isoPacketSize;
    m_maxXferSize = maxXferSize;

AttachDataBuffer_Exit:

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::Free()
{
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, m_index = %u", m_index);

    if (m_spinLock != nullptr)
    {
        WdfSpinLockAcquire(m_spinLock);
    }

    if (m_dataBufferMdl != nullptr)
    {
        IoFreeMdl(m_dataBufferMdl);
        m_dataBufferMdl = nullptr;
    }

    if (m_urbMemory != nullptr)
    {
        WdfObjectDelete(m_urbMemory);
        m_urbMemory = nullptr;
        m_urb = nullptr;
    }
    m_dataBuffer = nullptr;

    if (m_spinLock != nullptr)
    {
        WdfSpinLockRelease(m_spinLock);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
TransferObject::Reset()
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, m_index = %u", m_index);

    m_isCompleted = false;
    m_feedbackRemainder = 0;
    m_feedbackSamples = 0;
    m_presendSamples = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::SetUrbIsochronousParametersInput(
    ULONG                          startFrame,
    WDFUSBPIPE                     pipe,
    bool                           asap,
    EVT_WDF_OBJECT_CONTEXT_CLEANUP requestContextCleanup
)
{
    NTSTATUS              status = STATUS_SUCCESS;
    WDF_OBJECT_ATTRIBUTES attributes;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, startFrame = %u, asap = %!bool!, NumPackets = %u, PacketSize = %u, maxXferSize = %u, m_index = %u", startFrame, asap, m_numIsoPackets, m_isoPacketSize, m_maxXferSize, m_index);

    //
    // The previous request must already have been deleted by its completion processing (FreeRequest).
    // Never delete m_request here: it may still be owned by the I/O target or by a running completion routine.
    // This check is done before the scope_exit below so that a request this function did not create is never deleted.
    //
    if (m_request != nullptr)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "%!FUNC! m_request %p is still alive, m_index = %u", m_request, m_index);
        return STATUS_INVALID_DEVICE_STATE;
    }

    auto setUrbIsochronousParametersInScope = wil::scope_exit([&]() {
        if (!NT_SUCCESS(status))
        {
            if (status == STATUS_INVALID_PARAMETER)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, " - NumPackets = %d, PacketSize = %d, maxXferSize = %d, pipe = %p, m_dataBuffer = %p", m_numIsoPackets, m_isoPacketSize, m_maxXferSize, pipe, m_dataBuffer);
            }
            if (status == STATUS_UNSUCCESSFUL)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, " - ContiguousMemory = %p, m_request = %p", m_audioIsochronousEngine->GetContiguousMemory(), m_request);
            }
            Free();
        }

        if (!NT_SUCCESS(status))
        {
            WdfSpinLockAcquire(m_spinLock);

            // Since WdfRequestCreate is used to create the request within this function, the following call is unnecessary.
            // WdfRequestCompleteWithInformation(request, status, 0);
            if (m_request != nullptr)
            {
                WdfObjectDelete(m_request);
                m_request = nullptr;
            }
            WdfSpinLockRelease(m_spinLock);
        }
    });

    RETURN_NTSTATUS_IF_TRUE_ACTION(pipe == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_audioIsochronousEngine->GetContiguousMemory() == nullptr, status = STATUS_UNSUCCESSFUL, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_dataBuffer == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_numIsoPackets == 0, status = STATUS_UNSUCCESSFUL, status);

    // Since the context set by WdfDeviceInitSetRequestAttributes() is not applied to the request created here, a new ISOCHRONOUS_REQUEST_CONTEXT is set.
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ISOCHRONOUS_REQUEST_CONTEXT);
    attributes.ParentObject = m_deviceContext->Device;
    attributes.EvtCleanupCallback = requestContextCleanup;

    // If nullptr is specified for the WDFIOTARGET IoTarget in WdfRequestCreate(),
    // a BSOD with KMODE_EXCEPTION_NOT_HANDLED (1e) will occur in WdfRequestRetrieveInputWdmMdl().
    // If WDF_OBJECT_ATTRIBUTES::ParentObject is nullptr in WdfRequestCreate(),
    // a BSOD with DRIVER_IRQL_NOT_LESS_OR_EQUAL (d1) will occur in FxRequest::GetMdl within WdfRequestRetrieveInputWdmMdl().
    {
        WdfSpinLockAcquire(m_spinLock);
        status = WdfRequestCreate(&attributes, WdfUsbTargetPipeGetIoTarget(pipe), &m_request);
        WdfSpinLockRelease(m_spinLock);
    }
    RETURN_NTSTATUS_IF_FAILED_MSG(status, "WdfRequestCreate failed");

    {
        WdfSpinLockAcquire(m_spinLock);
        if (m_dataBufferMdl == nullptr)
        {
            // Using an MDL allocated with maxXferSize set to 0 causes a DRIVER_IRQL_NOT_LESS_OR_EQUAL (d1) BSOD in USBXHCI.SYS.
            m_dataBufferMdl = IoAllocateMdl(m_dataBuffer, (ULONG)m_maxXferSize, FALSE, FALSE, nullptr);
            if (m_dataBufferMdl == nullptr)
            {
                WdfSpinLockRelease(m_spinLock);
                status = STATUS_INSUFFICIENT_RESOURCES;
                RETURN_NTSTATUS_IF_FAILED(status);
            }
            MmBuildMdlForNonPagedPool(m_dataBufferMdl);
        }
        WdfSpinLockRelease(m_spinLock);
    }

    {
        WdfSpinLockAcquire(m_spinLock);
        if (m_urbMemory == nullptr)
        {
            //
            // Allocate memory for URB.
            //
            WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
            status = WdfUsbTargetDeviceCreateIsochUrb(m_deviceContext->UsbDevice, &attributes, m_numIsoPackets, &m_urbMemory, nullptr);

            if (!NT_SUCCESS(status))
            {
                WdfSpinLockRelease(m_spinLock);
                RETURN_NTSTATUS_IF_FAILED_MSG(status, "WdfUsbTargetDeviceCreateIsochUrb failed");
            }
            m_urb = static_cast<PURB>(WdfMemoryGetBuffer(m_urbMemory, nullptr));
        }
        WdfSpinLockRelease(m_spinLock);
    }

    ULONG siz = GET_ISO_URB_SIZE(m_numIsoPackets);

    //    RtlZeroMemory(m_urb, siz);

    {
        PPIPE_CONTEXT pipeContext = GetPipeContext(pipe);
        ULONG         TotalLength = pipeContext->TransferSizePerFrame;
        ULONG         numberOfFrames;
        ULONG         numberOfPackets;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - classic frames per irp       = %u", m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - frames per ms                = %u", m_deviceContext->FramesPerMs);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - max burst override           = %u", m_deviceContext->SupportedControl.MaxBurstOverride);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - bInterval                    = %u", m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.Interval);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - maximum packet size          = %u", m_audioIsochronousEngine->GetInputInterfaceAndPipe().PipeInfo.MaximumPacketSize);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - transfer size per frame      = %u", pipeContext->TransferSizePerFrame);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - transfer size per microframe = %u", pipeContext->TransferSizePerMicroframe);

        RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerFrame == 0, status = STATUS_UNSUCCESSFUL, status);

        if (m_deviceContext->IsDeviceSuperSpeed && m_deviceContext->SuperSpeedCompatible)
        {
            RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerMicroframe == 0, status = STATUS_UNSUCCESSFUL, status);
            numberOfFrames = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfPackets = TotalLength / pipeContext->TransferSizePerMicroframe;
        }
        else if (m_deviceContext->IsDeviceHighSpeed)
        {
            RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerMicroframe == 0, status = STATUS_UNSUCCESSFUL, status);
            numberOfFrames = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfPackets = TotalLength / pipeContext->TransferSizePerMicroframe;
        }
        else
        {
            numberOfPackets = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfFrames = numberOfPackets;
        }

        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.Hdr.Length           = %u", GET_ISO_URB_SIZE(numberOfPackets));
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.TransferBufferLength = %u", TotalLength);
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.NumberOfPackets      = %u", numberOfPackets);
    }

    m_urb->UrbIsochronousTransfer.StartFrame = startFrame;
    m_urb->UrbIsochronousTransfer.Hdr.Length = (USHORT)siz;
    m_urb->UrbIsochronousTransfer.Hdr.Function = URB_FUNCTION_ISOCH_TRANSFER;
    m_urb->UrbIsochronousTransfer.PipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(pipe);
    m_urb->UrbIsochronousTransfer.TransferBufferMDL = m_dataBufferMdl;
    m_urb->UrbIsochronousTransfer.NumberOfPackets = m_numIsoPackets;
    m_urb->UrbIsochronousTransfer.UrbLink = nullptr;

    {
        m_urb->UrbIsochronousTransfer.TransferFlags = USBD_TRANSFER_DIRECTION_IN | (asap ? USBD_START_ISO_TRANSFER_ASAP : 0);
        m_urb->UrbIsochronousTransfer.TransferBufferLength = m_numIsoPackets * m_isoPacketSize;

        for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
        {
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset = i * m_isoPacketSize;
            // Length is an output for isochronous IN. Arm it with 0 so a packet the stack
            // does not update is not mistaken for a full packet of captured data.
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Length = 0;
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Status = 0;
        }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.Hdr.Length           = %u", m_urb->UrbIsochronousTransfer.Hdr.Length);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.TransferBufferLength = %u", m_urb->UrbIsochronousTransfer.TransferBufferLength);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.NumberOfPackets      = %u", m_urb->UrbIsochronousTransfer.NumberOfPackets);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::SetUrbIsochronousParametersOutput(
    ULONG                          startFrame,
    WDFUSBPIPE                     pipe,
    bool                           asap,
    bool                           clearOutput,
    EVT_WDF_OBJECT_CONTEXT_CLEANUP requestContextCleanup
)
{
    NTSTATUS              status = STATUS_SUCCESS;
    WDF_OBJECT_ATTRIBUTES attributes;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, startFrame = %u, asap = %!bool!, NumPackets = %u, PacketSize = %u, maxXferSize = %u, m_index = %u", startFrame, asap, m_numIsoPackets, m_isoPacketSize, m_maxXferSize, m_index);

    //
    // See SetUrbIsochronousParametersInput: m_request must not exist here and must never be deleted by this function.
    //
    if (m_request != nullptr)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "%!FUNC! m_request %p is still alive, m_index = %u", m_request, m_index);
        return STATUS_INVALID_DEVICE_STATE;
    }

    auto setUrbIsochronousParametersOutScope = wil::scope_exit([&]() {
        if (!NT_SUCCESS(status))
        {
            if (status == STATUS_INVALID_PARAMETER)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, " - NumPackets = %d, PacketSize = %d, maxXferSize = %d, pipe = %p, m_dataBuffer = %p", m_numIsoPackets, m_isoPacketSize, m_maxXferSize, pipe, m_dataBuffer);
            }
            if (status == STATUS_UNSUCCESSFUL)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, " - ContiguousMemory = %p, m_request = %p", m_audioIsochronousEngine->GetContiguousMemory(), m_request);
            }
            Free();
        }

        if (!NT_SUCCESS(status))
        {
            WdfSpinLockAcquire(m_spinLock);

            // Since the request is created using WdfRequestCreate inside this function, the following call is unnecessary.
            // WdfRequestCompleteWithInformation(request, status, 0);
            if (m_request != nullptr)
            {
                WdfObjectDelete(m_request);
                m_request = nullptr;
            }
            WdfSpinLockRelease(m_spinLock);
        }
    });

    RETURN_NTSTATUS_IF_TRUE_ACTION(pipe == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_audioIsochronousEngine->GetContiguousMemory() == nullptr, status = STATUS_UNSUCCESSFUL, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_dataBuffer == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_numIsoPackets == 0, status = STATUS_UNSUCCESSFUL, status);

    // The context set by WdfDeviceInitSetRequestAttributes() is not applied to the request created here, so a new ISOCHRONOUS_REQUEST_CONTEXT is set.
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ISOCHRONOUS_REQUEST_CONTEXT);
    attributes.ParentObject = m_deviceContext->Device;
    attributes.EvtCleanupCallback = requestContextCleanup;

    // Specifying nullptr for the WDFIOTARGET IoTarget in WdfRequestCreate() causes a KMODE_EXCEPTION_NOT_HANDLED (1e) BSOD in WdfRequestRetrieveInputWdmMdl().
    // If WDF_OBJECT_ATTRIBUTES::ParentObject is set to nullptr in WdfRequestCreate(), a DRIVER_IRQL_NOT_LESS_OR_EQUAL (d1) BSOD occurs in FxRequest::GetMdl within WdfRequestRetrieveInputWdmMdl().
    {
        WdfSpinLockAcquire(m_spinLock);
        status = WdfRequestCreate(&attributes, WdfUsbTargetPipeGetIoTarget(pipe), &m_request);
        WdfSpinLockRelease(m_spinLock);
    }
    RETURN_NTSTATUS_IF_FAILED_MSG(status, "WdfRequestCreate failed");

    {
        WdfSpinLockAcquire(m_spinLock);
        if (m_dataBufferMdl == nullptr)
        {
            // Using an MDL allocated with maxXferSize set to 0 causes a DRIVER_IRQL_NOT_LESS_OR_EQUAL (d1) BSOD in USBXHCI.SYS.
            m_dataBufferMdl = IoAllocateMdl(m_dataBuffer, (ULONG)m_maxXferSize, FALSE, FALSE, nullptr);
            if (m_dataBufferMdl == nullptr)
            {
                WdfSpinLockRelease(m_spinLock);
                status = STATUS_INSUFFICIENT_RESOURCES;
                RETURN_NTSTATUS_IF_FAILED(status);
            }
            MmBuildMdlForNonPagedPool(m_dataBufferMdl);
        }
        WdfSpinLockRelease(m_spinLock);
    }

    {
        WdfSpinLockAcquire(m_spinLock);
        if (m_urbMemory == nullptr)
        {
            //
            // Allocate memory for URB.
            //
            WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
            status = WdfUsbTargetDeviceCreateIsochUrb(m_deviceContext->UsbDevice, &attributes, m_numIsoPackets, &m_urbMemory, nullptr);

            if (!NT_SUCCESS(status))
            {
                WdfSpinLockRelease(m_spinLock);
                RETURN_NTSTATUS_IF_FAILED_MSG(status, "WdfUsbTargetDeviceCreateIsochUrb failed");
            }
            m_urb = static_cast<PURB>(WdfMemoryGetBuffer(m_urbMemory, nullptr));
        }
        WdfSpinLockRelease(m_spinLock);
    }

    ULONG siz = GET_ISO_URB_SIZE(m_numIsoPackets);

    //    RtlZeroMemory(m_urb, siz);

    {
        PPIPE_CONTEXT pipeContext = GetPipeContext(pipe);
        ULONG         TotalLength = pipeContext->TransferSizePerFrame;
        ULONG         numberOfFrames;
        ULONG         numberOfPackets;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - classic frames per irp       = %u", m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - frames per ms                = %u", m_deviceContext->FramesPerMs);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - max burst override           = %u", m_deviceContext->SupportedControl.MaxBurstOverride);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - bInterval                    = %u", m_audioIsochronousEngine->GetOutputInterfaceAndPipe().PipeInfo.Interval);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - maximum packet size          = %u", m_audioIsochronousEngine->GetOutputInterfaceAndPipe().PipeInfo.MaximumPacketSize);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - transfer size per frame      = %u", pipeContext->TransferSizePerFrame);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - transfer size per microframe = %u", pipeContext->TransferSizePerMicroframe);

        RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerFrame == 0, status = STATUS_UNSUCCESSFUL, status);

        if (m_deviceContext->IsDeviceSuperSpeed && m_deviceContext->SuperSpeedCompatible)
        {
            RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerMicroframe == 0, status = STATUS_UNSUCCESSFUL, status);
            numberOfFrames = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfPackets = TotalLength / pipeContext->TransferSizePerMicroframe;
        }
        else if (m_deviceContext->IsDeviceHighSpeed)
        {
            RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerMicroframe == 0, status = STATUS_UNSUCCESSFUL, status);
            numberOfFrames = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfPackets = TotalLength / pipeContext->TransferSizePerMicroframe;
        }
        else
        {
            numberOfPackets = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfFrames = numberOfPackets;
        }

        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.Hdr.Length           = %u", GET_ISO_URB_SIZE(numberOfPackets));
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.TransferBufferLength = %u", TotalLength);
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.NumberOfPackets      = %u", numberOfPackets);
    }

    m_urb->UrbIsochronousTransfer.StartFrame = startFrame;
    m_urb->UrbIsochronousTransfer.Hdr.Length = (USHORT)siz;
    m_urb->UrbIsochronousTransfer.Hdr.Function = URB_FUNCTION_ISOCH_TRANSFER;
    m_urb->UrbIsochronousTransfer.PipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(pipe);
    m_urb->UrbIsochronousTransfer.TransferBufferMDL = m_dataBufferMdl;
    m_urb->UrbIsochronousTransfer.NumberOfPackets = m_numIsoPackets;
    m_urb->UrbIsochronousTransfer.UrbLink = nullptr;

    {
        ULONG totalProcessedBytes = 0;
        m_urb->UrbIsochronousTransfer.TransferFlags = USBD_TRANSFER_DIRECTION_OUT | (asap ? USBD_START_ISO_TRANSFER_ASAP : 0);
        m_urb->UrbIsochronousTransfer.TransferBufferLength = m_streamObject->CalculateTransferSizeAndSetURB(m_index, m_urb, startFrame, m_numIsoPackets, m_maxXferSize, GetLockDelayCount(), &m_asyncPacketsCount, &m_syncPacketsCount);

        // While the duplex mixer waits for ASIO credit, don't play the previous lap again.
        if (clearOutput)
        {
            RtlZeroMemory(m_dataBuffer, m_urb->UrbIsochronousTransfer.TransferBufferLength);
        }
        DecrementLockDelayCount();

        WdfSpinLockAcquire(m_spinLock);
        for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
        {
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Status = 0;
            m_isoPacketBuffer[i] = &(m_dataBuffer[m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset]);
            m_isoPacketLength[i] = m_urb->UrbIsochronousTransfer.IsoPacket[i].Length;
            m_totalProcessedBytesSoFar[i] = totalProcessedBytes;
            totalProcessedBytes += m_urb->UrbIsochronousTransfer.IsoPacket[i].Length;
        }
        ++m_packetGeneration;
        WdfSpinLockRelease(m_spinLock);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.Hdr.Length           = %u", m_urb->UrbIsochronousTransfer.Hdr.Length);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.TransferBufferLength = %u", m_urb->UrbIsochronousTransfer.TransferBufferLength);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.NumberOfPackets      = %u", m_urb->UrbIsochronousTransfer.NumberOfPackets);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::SetUrbIsochronousParametersFeedback(
    ULONG                          startFrame,
    WDFUSBPIPE                     pipe,
    bool                           asap,
    EVT_WDF_OBJECT_CONTEXT_CLEANUP requestContextCleanup
)
{
    NTSTATUS              status = STATUS_SUCCESS;
    WDF_OBJECT_ATTRIBUTES attributes;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, startFrame = %u, asap = %!bool!, NumPackets = %u, PacketSize = %u, maxXferSize = %u, m_index = %u", startFrame, asap, m_numIsoPackets, m_isoPacketSize, m_maxXferSize, m_index);

    //
    // See SetUrbIsochronousParametersInput: m_request must not exist here and must never be deleted by this function.
    //
    if (m_request != nullptr)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "%!FUNC! m_request %p is still alive, m_index = %u", m_request, m_index);
        return STATUS_INVALID_DEVICE_STATE;
    }

    auto setUrbIsochronousParametersFeedbackScope = wil::scope_exit([&]() {
        if (!NT_SUCCESS(status))
        {
            if (status == STATUS_INVALID_PARAMETER)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, " - NumPackets = %d, PacketSize = %d, maxXferSize = %d, pipe = %p, m_dataBuffer = %p", m_numIsoPackets, m_isoPacketSize, m_maxXferSize, pipe, m_dataBuffer);
            }
            if (status == STATUS_UNSUCCESSFUL)
            {
                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, " - ContiguousMemory = %p, m_request = %p", m_audioIsochronousEngine->GetContiguousMemory(), m_request);
            }
            Free();
        }

        if (!NT_SUCCESS(status))
        {
            WdfSpinLockAcquire(m_spinLock);

            // Since the request is created using WdfRequestCreate inside this function, the following call is unnecessary.
            // WdfRequestCompleteWithInformation(request, status, 0);
            if (m_request != nullptr)
            {
                WdfObjectDelete(m_request);
                m_request = nullptr;
            }
            WdfSpinLockRelease(m_spinLock);
        }
    });

    RETURN_NTSTATUS_IF_TRUE_ACTION(pipe == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_audioIsochronousEngine->GetContiguousMemory() == nullptr, status = STATUS_UNSUCCESSFUL, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_dataBuffer == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_numIsoPackets == 0, status = STATUS_UNSUCCESSFUL, status);

    // The context set by WdfDeviceInitSetRequestAttributes() is not applied to the request created here, so a new ISOCHRONOUS_REQUEST_CONTEXT is set.
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, ISOCHRONOUS_REQUEST_CONTEXT);
    attributes.ParentObject = m_deviceContext->Device;
    attributes.EvtCleanupCallback = requestContextCleanup;

    // If nullptr is specified for the WDFIOTARGET IoTarget in WdfRequestCreate(), a KMODE_EXCEPTION_NOT_HANDLED (1e) BSOD occurs in WdfRequestRetrieveInputWdmMdl().
    // If WDF_OBJECT_ATTRIBUTES::ParentObject is set to nullptr in WdfRequestCreate(), a DRIVER_IRQL_NOT_LESS_OR_EQUAL (d1) BSOD occurs in FxRequest::GetMdl within WdfRequestRetrieveInputWdmMdl().
    {
        WdfSpinLockAcquire(m_spinLock);
        status = WdfRequestCreate(&attributes, WdfUsbTargetPipeGetIoTarget(pipe), &m_request);
        WdfSpinLockRelease(m_spinLock);
    }
    RETURN_NTSTATUS_IF_FAILED_MSG(status, "WdfRequestCreate failed");

    {
        WdfSpinLockAcquire(m_spinLock);
        if (m_dataBufferMdl == nullptr)
        {
            // Using an MDL allocated with maxXferSize set to 0 causes a DRIVER_IRQL_NOT_LESS_OR_EQUAL (d1) BSOD in USBXHCI.SYS.
            m_dataBufferMdl = IoAllocateMdl(m_dataBuffer, (ULONG)m_maxXferSize, FALSE, FALSE, nullptr);
            if (m_dataBufferMdl == nullptr)
            {
                WdfSpinLockRelease(m_spinLock);
                status = STATUS_INSUFFICIENT_RESOURCES;
                RETURN_NTSTATUS_IF_FAILED(status);
            }

            MmBuildMdlForNonPagedPool(m_dataBufferMdl);
        }
        WdfSpinLockRelease(m_spinLock);
    }

    {
        WdfSpinLockAcquire(m_spinLock);
        if (m_urbMemory == nullptr)
        {
            //
            // Allocate memory for URB.
            //
            WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
            status = WdfUsbTargetDeviceCreateIsochUrb(m_deviceContext->UsbDevice, &attributes, m_numIsoPackets, &m_urbMemory, nullptr);

            if (!NT_SUCCESS(status))
            {
                WdfSpinLockRelease(m_spinLock);
                RETURN_NTSTATUS_IF_FAILED_MSG(status, "WdfUsbTargetDeviceCreateIsochUrb failed");
            }
            m_urb = static_cast<PURB>(WdfMemoryGetBuffer(m_urbMemory, nullptr));
        }
        WdfSpinLockRelease(m_spinLock);
    }

    ULONG siz = GET_ISO_URB_SIZE(m_numIsoPackets);

    //    RtlZeroMemory(m_urb, siz);

    {
        PPIPE_CONTEXT pipeContext = GetPipeContext(pipe);
        ULONG         TotalLength = pipeContext->TransferSizePerFrame;
        ULONG         numberOfFrames;
        ULONG         numberOfPackets;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - classic frames per irp       = %u", m_audioIsochronousEngine->GetAudioStreamPropertySet().ClassicFramesPerIrp);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - frames per ms                = %u", m_deviceContext->FramesPerMs);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - max burst override           = %u", m_deviceContext->SupportedControl.MaxBurstOverride);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - bInterval                    = %u", m_audioIsochronousEngine->GetFeedbackInterfaceAndPipe().PipeInfo.Interval);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - maximum packet size          = %u", m_audioIsochronousEngine->GetFeedbackInterfaceAndPipe().PipeInfo.MaximumPacketSize);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - transfer size per frame      = %u", pipeContext->TransferSizePerFrame);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - transfer size per microframe = %u", pipeContext->TransferSizePerMicroframe);

        RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerFrame == 0, status = STATUS_UNSUCCESSFUL, status);

        if (m_deviceContext->IsDeviceSuperSpeed && m_deviceContext->SuperSpeedCompatible)
        {
            RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerMicroframe == 0, status = STATUS_UNSUCCESSFUL, status);
            numberOfFrames = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfPackets = TotalLength / pipeContext->TransferSizePerMicroframe;
        }
        else if (m_deviceContext->IsDeviceHighSpeed)
        {
            RETURN_NTSTATUS_IF_TRUE_ACTION(pipeContext->TransferSizePerMicroframe == 0, status = STATUS_UNSUCCESSFUL, status);
            numberOfFrames = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfPackets = TotalLength / pipeContext->TransferSizePerMicroframe;
        }
        else
        {
            numberOfPackets = TotalLength / pipeContext->TransferSizePerFrame;
            numberOfFrames = numberOfPackets;
        }

        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.Hdr.Length           = %u", GET_ISO_URB_SIZE(numberOfPackets));
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.TransferBufferLength = %u", TotalLength);
        // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "old UrbIsochronousTransfer.NumberOfPackets      = %u", numberOfPackets);
    }

    m_urb->UrbIsochronousTransfer.StartFrame = startFrame;
    m_urb->UrbIsochronousTransfer.Hdr.Length = (USHORT)siz;
    m_urb->UrbIsochronousTransfer.Hdr.Function = URB_FUNCTION_ISOCH_TRANSFER;
    m_urb->UrbIsochronousTransfer.PipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(pipe);
    m_urb->UrbIsochronousTransfer.TransferBufferMDL = m_dataBufferMdl;
    // TEMPORARY WORKAROUND: There is no description in isorwrc : m_Urb->UrbIsochronousTransfer.TransferBuffer       = nullptr;
    m_urb->UrbIsochronousTransfer.NumberOfPackets = m_numIsoPackets;
    m_urb->UrbIsochronousTransfer.UrbLink = nullptr;

    {
        m_urb->UrbIsochronousTransfer.TransferFlags = USBD_TRANSFER_DIRECTION_IN | (asap ? USBD_START_ISO_TRANSFER_ASAP : 0);
        m_urb->UrbIsochronousTransfer.TransferBufferLength = m_numIsoPackets * m_isoPacketSize;

        for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
        {
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset = i * m_isoPacketSize;
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Length = 0;
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Status = 0;
            m_isoPacketBuffer[i] = &(m_dataBuffer[m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset]);
        }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.Hdr.Length           = %u", m_urb->UrbIsochronousTransfer.Hdr.Length);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.TransferBufferLength = %u", m_urb->UrbIsochronousTransfer.TransferBufferLength);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - UrbIsochronousTransfer.NumberOfPackets      = %u", m_urb->UrbIsochronousTransfer.NumberOfPackets);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::FreeRequest()
{
    NTSTATUS status = STATUS_SUCCESS;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, m_index = %u", m_index);

    WdfSpinLockAcquire(m_spinLock);
    InterlockedExchange(&m_requestState, toLONG(RequestState::Idle));
    if (m_request != nullptr)
    {
        // Don't call WdfRequestComplete() on a Request created with WdfRequestCreate(); instead, call WdfObjectDelete().
        // https://learn.microsoft.com/ja-jp/windows-hardware/drivers/ddi/wdfrequest/nf-wdfrequest-wdfrequestcreate
        // https://learn.microsoft.com/ja-jp/windows-hardware/drivers/wdf/completing-i-o-requests
        // Calling WdfRequestCompleteWithInformation() causes a BSOD.
        // WdfRequestCompleteWithInformation(Request, status = STATUS_SUCCESS, length);
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "Call WdfObjectDelete");
        WdfObjectDelete(m_request);
        m_request = nullptr;
    }

    WdfSpinLockRelease(m_spinLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit %!STATUS!", status);

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::DumpUrbPacket(
    LPCSTR label
)
{

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "%s", label);

    WdfSpinLockAcquire(m_spinLock);
    if (m_urb != nullptr)
    {
        ULONG numberOfPackets = m_urb->UrbIsochronousTransfer.NumberOfPackets;
        // ULONG numberOfPackets = 1;
        for (ULONG i = 0; i < numberOfPackets; i++)
        {
            CHAR outputString[100] = "";
            sprintf_s(outputString, sizeof(outputString), "[%d] Urb IsoPacket [%d] Offset %d", m_index, i, m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset);
            DumpByteArray(outputString, (UCHAR *)&(m_dataBuffer[m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset]), m_urb->UrbIsochronousTransfer.IsoPacket[i].Length);
        }
    }
    WdfSpinLockRelease(m_spinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::SendIsochronousRequest(
    IsoDirection                       direction,
    PFN_WDF_REQUEST_COMPLETION_ROUTINE completionRoutine
)
{
    NTSTATUS                     status = STATUS_SUCCESS;
    WDFUSBPIPE                   pipe = nullptr;
    PISOCHRONOUS_REQUEST_CONTEXT requestContext = nullptr;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, m_index = %u", m_index);

    auto sendIsochronousRequestScope = wil::scope_exit([&]() {
    });

    RETURN_NTSTATUS_IF_TRUE_ACTION(m_deviceContext->Device == nullptr, status = STATUS_UNSUCCESSFUL, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_request == nullptr, status = STATUS_UNSUCCESSFUL, status);

    WdfSpinLockAcquire(m_spinLock);

    if (direction == IsoDirection::In)
    {
        pipe = m_audioIsochronousEngine->GetInputInterfaceAndPipe().Pipe;
    }
    else if (direction == IsoDirection::Out)
    {
        pipe = m_audioIsochronousEngine->GetOutputInterfaceAndPipe().Pipe;
    }
    else
    {
        pipe = m_audioIsochronousEngine->GetFeedbackInterfaceAndPipe().Pipe;
    }

    requestContext = GetIsochronousRequestContext(m_request);
    NT_ASSERT(requestContext != nullptr);

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "GetIsochronousRequestContext(request) = %p", requestContext);

    //
    // Associate the URB with the request.
    // WdfUsbTargetPipeFormatRequestForUrb is called while holding m_spinLock intentionally.
    // It can be called at IRQL <= DISPATCH_LEVEL, only formats the request without issuing I/O, so the impact on the lock hold time is small.
    // WdfRequestSend is called outside the lock.
    //
    status = WdfUsbTargetPipeFormatRequestForUrb(pipe, m_request, m_urbMemory, nullptr);
    if (!NT_SUCCESS(status))
    {
        WdfSpinLockRelease(m_spinLock);
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfUsbTargetPipeFormatRequestForUrb failed");
        return status;
    }
    WdfRequestSetCompletionRoutine(m_request, completionRoutine, requestContext);

    requestContext->DeviceContext = m_deviceContext;
    requestContext->IsochronousRequestSpinLock = m_deviceContext->IsochronousRequestSpinLock;

    {
        WdfSpinLockAcquire(requestContext->IsochronousRequestSpinLock);
        requestContext->AudioIsochronousEngine = m_audioIsochronousEngine;
        requestContext->AudioIsochronousEngine->AddRef();

        requestContext->StreamObject = m_streamObject;
        requestContext->StreamObject->AddRef();

        requestContext->TransferObject = this;
        requestContext->TransferObject->AddRef();
        requestContext->ReleaseWorkItem = m_releaseWorkItem;

        WdfSpinLockRelease(requestContext->IsochronousRequestSpinLock);
    }

    WdfSpinLockRelease(m_spinLock);

#if defined(DBG)
    if (false)
    {
        DumpUrbPacket("SendIsochronousRequest");
    }
#endif

    //
    // Count the request as outstanding before it is handed to the I/O target.
    // The count is decremented by TransferObject::EvtWorkItemFunction after the completion routine has finished
    // and the references held by ISOCHRONOUS_REQUEST_CONTEXT have been released, or below if WdfRequestSend fails.
    //
    m_streamObject->IncrementPendingRequests();

    InterlockedExchange(&m_requestState, toLONG(RequestState::Sending));
    if (WdfRequestSend(m_request, WdfUsbTargetPipeGetIoTarget(pipe), WDF_NO_SEND_OPTIONS) == FALSE)
    {
        InterlockedExchange(&m_requestState, toLONG(RequestState::Idle));
        status = WdfRequestGetStatus(m_request);

        WdfSpinLockAcquire(requestContext->IsochronousRequestSpinLock);
        AudioIsochronousEngine * audioIsochronousEngine = requestContext->AudioIsochronousEngine;
        StreamObject *           streamObject = requestContext->StreamObject;
        TransferObject *         transferObject = requestContext->TransferObject;

        requestContext->TransferObject = nullptr;
        requestContext->StreamObject = nullptr;
        requestContext->AudioIsochronousEngine = nullptr;
        requestContext->ReleaseWorkItem = nullptr;
        WdfSpinLockRelease(requestContext->IsochronousRequestSpinLock);

        if (streamObject != nullptr)
        {
            streamObject->Release();
            streamObject = nullptr;
        }

        if (audioIsochronousEngine != nullptr)
        {
            audioIsochronousEngine->Release();
            audioIsochronousEngine = nullptr;
        }

        if (transferObject != nullptr)
        {
            transferObject->Release();
            transferObject = nullptr;
        }

        //
        // The request was not sent, so no completion routine will run for it.
        // The StreamObject is still referenced by this TransferObject's owner (AudioIsochronousEngine::m_streamObject).
        //
        m_streamObject->DecrementPendingRequests();

        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfRequestSend failed %!STATUS!", status);
        return NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
    }

    // An inline completion already returned the slot to Idle. If stop raced the
    // send, CancelRequestAll may have visited this slot before it was in flight.
    if ((InterlockedCompareExchange(&m_requestState, toLONG(RequestState::InFlight), toLONG(RequestState::Sending)) == toLONG(RequestState::Sending)) &&
        m_streamObject->IsTerminateStream())
    {
        CancelRequest();
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::CancelRequest()
{
    NTSTATUS status = STATUS_SUCCESS;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, direction = %s, m_index = %u", GetDirectionString(m_direction), m_index);

    if (InterlockedCompareExchange(&m_requestState, toLONG(RequestState::Cancelling), toLONG(RequestState::InFlight)) == toLONG(RequestState::InFlight))
    {
        //
        // Only request cancellation here. Ownership of the sent request stays with the completion path:
        //  - ISOCHRONOUS_REQUEST_CONTEXT keeps its references to AudioIsochronousEngine / StreamObject / TransferObject
        //    until the completion routine has run, so none of them can be destroyed while the request is outstanding.
        //  - The completion processing deletes the request (FreeRequest) and decrements the pending request count.
        //  - StopIsoStream() waits for the pending request count to reach zero before releasing the objects.
        //
        // Keep the request object valid while canceling the sent request, because the completion routine may delete it concurrently.
        // https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/synchronizing-cancellation-of-sent-requests
        //
        WDFREQUEST request = nullptr;

        WdfSpinLockAcquire(m_spinLock);
        if (m_request != nullptr)
        {
            request = m_request;
            WdfObjectReference(request);
        }
        WdfSpinLockRelease(m_spinLock);

        if (request != nullptr)
        {
            WdfRequestCancelSentRequest(request);
            WdfObjectDereference(request);
        }
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit %!STATUS!", status);

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::SetCompletionTime(
    ULONGLONG qpcPosition,
    ULONGLONG periodQPCPosition
)
{
    WdfSpinLockAcquire(m_spinLock);
    m_qpcPosition = qpcPosition;
    m_periodQPCPosition = periodQPCPosition;
    WdfSpinLockRelease(m_spinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
USBD_STATUS
TransferObject::GetUSBDStatus()
{
    USBD_STATUS usbdStatus = USBD_STATUS_SUCCESS;

    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    WdfSpinLockAcquire(m_spinLock);
    if (m_urb == nullptr)
    {
        // Treat it as a success
        usbdStatus = USBD_STATUS_SUCCESS;
    }
    else
    {
        usbdStatus = m_urb->UrbHeader.Status;
    }
    WdfSpinLockRelease(m_spinLock);

    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return usbdStatus;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG
TransferObject::GetStartFrame()
{
    ULONG startFrame = 0;
    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    WdfSpinLockAcquire(m_spinLock);
    if (m_urb != nullptr)
    {
        startFrame = m_urb->UrbIsochronousTransfer.StartFrame;
    }
    WdfSpinLockRelease(m_spinLock);

    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return startFrame;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
TransferObject::UpdateTransferredBytesInThisIrp(ULONG & transferredBytesInThisIrp, ULONG * invalidPacket)
{
    NTSTATUS status = STATUS_SUCCESS;
    transferredBytesInThisIrp = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    WdfSpinLockAcquire(m_spinLock);

    if (m_urb != nullptr)
    {
        switch (m_direction)
        {
        case IsoDirection::In: {
            for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
            {
                USBD_STATUS usbdStatus = m_urb->UrbIsochronousTransfer.IsoPacket[i].Status;
                if (!USBD_SUCCESS(usbdStatus))
                {
                    TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "in frame %u iso packet %d : failed with status %08x, %d bytes", m_urb->UrbIsochronousTransfer.StartFrame, i, usbdStatus, m_urb->UrbIsochronousTransfer.IsoPacket[i].Length);
                    status = STATUS_UNSUCCESSFUL;
                }
                else
                {
                    const ULONG length = m_isoPacketLength[i];
                    if (length != m_urb->UrbIsochronousTransfer.IsoPacket[i].Length)
                    {
                        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "IN frame %u packet %u: rejected %u bytes, capacity %u bytes", m_urb->UrbIsochronousTransfer.StartFrame, i, m_urb->UrbIsochronousTransfer.IsoPacket[i].Length, m_isoPacketSize);
                        status = STATUS_DEVICE_DATA_ERROR;
                        if (invalidPacket != nullptr)
                        {
                            ++(*invalidPacket);
                        }
                        continue;
                    }
                    transferredBytesInThisIrp += length;
                    const auto & input = m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty;
                    const ULONG samples = length / input.BytesPerBlock;
                    if ((samples + 1 < input.SamplesPerPacket) || (samples > input.SamplesPerPacket + 1))
                    {
                        if (m_lockDelayCount == 0)
                        {
                            if (length != 0)
                            {
                                TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "in frame %u iso packet %d : invalid length %u bytes, in %u bytes per sample, %u samples per packet", m_urb->UrbIsochronousTransfer.StartFrame, i, length, m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock, m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.SamplesPerPacket);

                                if (invalidPacket != nullptr)
                                {
                                    ++(*invalidPacket);
                                }
                                // SPEC-COMPLIANT: No error handling needed for now - may be revisited if requirements change
                            }
                            else
                            {
                                TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "in frame %u iso packet %d : zero length, in %u bytes per sample, %u samples per packet", m_urb->UrbIsochronousTransfer.StartFrame, i, m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock, m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.SamplesPerPacket);
                            }
                        }
                        else
                        {
                            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "in frame %u iso packet %d : invalid length %u bytes , LOCK DELAY ENABLE", m_urb->UrbIsochronousTransfer.StartFrame, i, length);
                        }
                    }
                    if (length != 0)
                    {
                        ULONG measuredSampleRate = m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MeasuredSampleRate;
                        // detecting sampling rate
                        bool updated = m_streamObject->CalculateSampleRate(true, m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock, m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.PacketsPerSec, length, measuredSampleRate);
                        m_audioIsochronousEngine->SetMeasuredSampleRate(true, measuredSampleRate);
                        if (updated)
                        {
                            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - InputMeasuredSampleRate = %d", m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.MeasuredSampleRate);
                        }
                    }
                }
            }
        }
        break;
        case IsoDirection::Out: {
            // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - NumberOfPackets = %d", m_urb->UrbIsochronousTransfer.NumberOfPackets);
            for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
            {
                USBD_STATUS usbdStatus = m_urb->UrbIsochronousTransfer.IsoPacket[i].Status;

                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%d] length = %d, status = %!STATUS!", i, m_urb->UrbIsochronousTransfer.IsoPacket[i].Length, usbdStatus);
                if (!USBD_SUCCESS(usbdStatus))
                {
                    TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "OUT frame %u iso packet %u at index %d: failed with status %08x, requested %u bytes", m_urb->UrbIsochronousTransfer.StartFrame, i, m_index, usbdStatus, m_isoPacketLength[i]);
                    status = STATUS_UNSUCCESSFUL;
                    // SPEC-COMPLIANT: No error handling needed for now - may be revisited if requirements change
                }
                else
                {
                    ULONG measuredSampleRate = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.MeasuredSampleRate;

                    // The following two comments are from sample code in Microsoft's documentation.
                    // Length is a return value for isochronous IN transfers.
                    // Length is ignored by the USB driver stack for isochronous OUT transfers.
                    // https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/transfer-data-to-isochronous-endpoints
                    // For this reason, it is not possible to detect when a sample ends in the middle of a packet.

                    // detecting sampling rate
                    ULONG length = m_isoPacketLength[i];
                    bool  updated = m_streamObject->CalculateSampleRate(false, m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.BytesPerBlock, m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.PacketsPerSec, length, measuredSampleRate);
                    m_audioIsochronousEngine->SetMeasuredSampleRate(false, measuredSampleRate);
                    if (updated)
                    {
                        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - OutputMeasuredSampleRate = %d", m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.MeasuredSampleRate);
                    }
                }
            }
            // Count the scheduled span even when a failed OUT reports fewer bytes.
            transferredBytesInThisIrp = m_totalProcessedBytesSoFar[m_numIsoPackets - 1] + m_isoPacketLength[m_numIsoPackets - 1];
        }
        break;
        case IsoDirection::Feedback: {
            for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
            {
                USBD_STATUS usbdStatus = m_urb->UrbIsochronousTransfer.IsoPacket[i].Status;
                const ULONG length = m_urb->UrbIsochronousTransfer.IsoPacket[i].Length;
                if (!USBD_SUCCESS(usbdStatus) || ((length != 3) && (length != 4)) || (length > m_isoPacketSize))
                {
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Ignoring incomplete feedback frame %u, packet %u, status %08x, %u bytes", m_urb->UrbIsochronousTransfer.StartFrame, i, usbdStatus, length);
                    status = STATUS_UNSUCCESSFUL;
                }
                else
                {
                    transferredBytesInThisIrp += length;
                }
            }
        }
        break;
        default:
            break;
        }
        m_transferredBytesInThisIrp = transferredBytesInThisIrp;
        m_totalBytesProcessed += transferredBytesInThisIrp;
    }

    WdfSpinLockRelease(m_spinLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit, m_index = %u, %s, m_transferredBytesInThisIrp = %u, m_totalBytesProcessed = %u", m_index, GetDirectionString(m_direction), m_transferredBytesInThisIrp, m_totalBytesProcessed);

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::RecordIsoPacketLength()
{
    ULONG totalProcessedBytes = 0;
    const ULONG bytesPerBlock = m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.BytesPerBlock;

    ASSERT(m_direction == IsoDirection::In);
    ASSERT(m_urb != nullptr);
    ASSERT(m_urb->UrbIsochronousTransfer.NumberOfPackets == m_numIsoPackets);

    WdfSpinLockAcquire(m_spinLock);
    for (ULONG i = 0; i < m_numIsoPackets; ++i)
    {
        // Treat failed packets (for example, ones that were not accessed because the URB
        // was late) as empty, so stale buffer contents are not delivered as captured audio.
        ULONG length = m_urb->UrbIsochronousTransfer.IsoPacket[i].Length;
        if (!USBD_SUCCESS(m_urb->UrbIsochronousTransfer.IsoPacket[i].Status) || (length > m_isoPacketSize) || (length % bytesPerBlock != 0))
        {
            length = 0;
        }
        m_isoPacketBuffer[i] = &m_dataBuffer[i * m_isoPacketSize];
        m_totalProcessedBytesSoFar[i] = totalProcessedBytes;
        m_isoPacketLength[i] = length;
        totalProcessedBytes += length;
    }
    ++m_packetGeneration;
    WdfSpinLockRelease(m_spinLock);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool TransferObject::IsEmptyInputUrb()
{
    bool empty = true;

    ASSERT(m_direction == IsoDirection::In);

    WdfSpinLockAcquire(m_spinLock);

    if (m_urb == nullptr)
    {
        empty = false;
    }
    else
    {
        for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
        {
            if (!USBD_SUCCESS(m_urb->UrbIsochronousTransfer.IsoPacket[i].Status) || (m_urb->UrbIsochronousTransfer.IsoPacket[i].Length != 0))
            {
                empty = false;
                break;
            }
        }
    }

    WdfSpinLockRelease(m_spinLock);

    return empty;
}

//
// Keep the capture timeline moving after a failed packet or a short run of entirely
// empty transfers. A successful zero length alone doesn't tell us why the data is missing.
//
_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG TransferObject::ReplaceLostInputPackets(
    bool replaceAll
)
{
    const auto &    propertySet = m_audioIsochronousEngine->GetAudioStreamPropertySet();
    const ULONGLONG sampleRate = propertySet.AudioProperty.SampleRate;
    const ULONGLONG packetsPerSec = propertySet.InputProperty.PacketsPerSec;
    const ULONG     bytesPerBlock = propertySet.InputProperty.BytesPerBlock;
    ULONG           replaced = 0;

    ASSERT(m_direction == IsoDirection::In);

    if ((sampleRate == 0) || (packetsPerSec == 0) || (bytesPerBlock == 0) || (m_isoPacketSize < bytesPerBlock))
    {
        return 0;
    }

    const ULONG maxBytes = (m_isoPacketSize / bytesPerBlock) * bytesPerBlock;

    WdfSpinLockAcquire(m_spinLock);

    if (m_urb != nullptr)
    {
        const ULONGLONG firstPacket = (ULONGLONG)m_urb->UrbIsochronousTransfer.StartFrame * packetsPerSec / 1000;

        for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
        {
            if (!replaceAll && USBD_SUCCESS(m_urb->UrbIsochronousTransfer.IsoPacket[i].Status))
            {
                continue;
            }

            // Spread the fractional samples per packet the way the device does, by packet number.
            const ULONGLONG packet = firstPacket + i;
            const ULONG     samples = (ULONG)(((packet + 1) * sampleRate / packetsPerSec) - (packet * sampleRate / packetsPerSec));
            const ULONG     bytes = min(samples * bytesPerBlock, maxBytes);
            const ULONG     offset = m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset;

            if ((m_dataBuffer == nullptr) || (offset > m_maxXferSize) || (bytes > m_maxXferSize - offset))
            {
                continue;
            }

            const auto & original = m_urb->UrbIsochronousTransfer.IsoPacket[i];
            TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "IN frame %u index %d packet %u before replacement: status %08x, %u bytes, substituting %u bytes", m_urb->UrbIsochronousTransfer.StartFrame, m_index, i, original.Status, original.Length, bytes);
            RtlZeroMemory(&m_dataBuffer[offset], bytes);
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Length = bytes;
            m_urb->UrbIsochronousTransfer.IsoPacket[i].Status = USBD_STATUS_SUCCESS;
            ++replaced;
        }

        if (replaced != 0)
        {
            TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "IN frame %u index %d: %u of %u packets (%s) replaced with silence", m_urb->UrbIsochronousTransfer.StartFrame, m_index, replaced, m_urb->UrbIsochronousTransfer.NumberOfPackets, replaceAll ? "empty transfer" : "failed");
        }
    }

    WdfSpinLockRelease(m_spinLock);

    return replaced;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG TransferObject::GetFeedbackSum(ULONG & validFeedback)
{
    ULONG feedbackSum = 0;
    validFeedback = 0;

    ASSERT(m_direction == IsoDirection::Feedback);
    ASSERT(m_urb != nullptr);
    ASSERT(m_urb->UrbIsochronousTransfer.NumberOfPackets == m_numIsoPackets);

    for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
    {

        // The packet can be unaligned, and full-speed feedback is only three bytes.
        ULONG feedbackValue = 0;
        const ULONG length = m_urb->UrbIsochronousTransfer.IsoPacket[i].Length;
        if (((length != 3) && (length != sizeof(feedbackValue))) || (length > m_isoPacketSize))
        {
            TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Invalid feedback packet %u, %u bytes", i, length);
            validFeedback = 0;
            return 0;
        }
        RtlCopyMemory(&feedbackValue, m_isoPacketBuffer[i], length);
        if (m_lockDelayCount != 0)
        {
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "feedback frame %u, value %08x, LOCK DELAY ENABLED.", m_urb->UrbIsochronousTransfer.StartFrame, feedbackValue);
        }
        else
        {
            if ((i == 0) && (feedbackValue != 0))
            {
                m_streamObject->SetFeedbackStale(m_urb->UrbIsochronousTransfer.StartFrame, feedbackValue);
            }
            if (m_streamObject->IsFeedbackStable())
            {
                feedbackSum += feedbackValue;
                ++validFeedback;
            }
        }
    }
    return feedbackSum;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::UpdatePositionsIn(ULONG transferredSamplesInThisIrp)
{
    ASSERT(m_direction == IsoDirection::In);
    ASSERT(m_urb != nullptr);

    for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
    {
        m_streamObject->UpdatePositionsIn(m_isoPacketLength[i]);
    }
    m_feedbackSamples = transferredSamplesInThisIrp;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::CompensateNonFeedbackOutput(
    ULONG transferredSamplesInThisIrp
)
{
    if (m_presendSamples != 0)
    {
        m_streamObject->AddCompensateSamples((LONG)transferredSamplesInThisIrp - (LONG)m_presendSamples);
        m_presendSamples = 0;
    }
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::SetPresendSamples(
    ULONG presendSamples
)
{
    m_presendSamples = presendSamples;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::SetFeedbackSamples(
    ULONG feedbackSamples
)
{
    m_feedbackSamples = feedbackSamples;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG TransferObject::GetFeedbackSamples()
{
    return m_feedbackSamples;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
IsoDirection
TransferObject::GetDirection()
{
    return m_direction;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
LONG TransferObject::GetIndex()
{
    return m_index;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG
TransferObject::GetNumPackets(
)
{
    WdfSpinLockAcquire(m_spinLock);
    ULONG NumPackets = m_numIsoPackets;
    WdfSpinLockRelease(m_spinLock);

    return NumPackets;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
PUCHAR
TransferObject::GetDataBuffer()
{
    WdfSpinLockAcquire(m_spinLock);
    PUCHAR DataBuffer = m_dataBuffer;
    WdfSpinLockRelease(m_spinLock);
    return DataBuffer;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG
TransferObject::GetTransferredBytesInThisIrp()
{
    WdfSpinLockAcquire(m_spinLock);
    ULONG transferredBytesInThisIrp = m_transferredBytesInThisIrp;
    WdfSpinLockRelease(m_spinLock);

    return transferredBytesInThisIrp;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool TransferObject::GetRecordedIsoPacket(
    ULONG     isoPacket,
    LONGLONG  generation,
    PUCHAR &  buffer,
    ULONG &   length,
    ULONG &   processedBytes
)
{
    if (isoPacket >= m_numIsoPackets)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Packet %u outside transfer of %u packets", isoPacket, m_numIsoPackets);
        return false;
    }

    // A completion can recycle this slot after the mixer reads the completed
    // packet counts. Read the pointer, length and timestamp offset together.
    WdfSpinLockAcquire(m_spinLock);
    const bool ready = (m_packetGeneration != 0) && (!generation || (generation == m_packetGeneration));
    if (ready)
    {
        buffer = m_isoPacketBuffer[isoPacket];
        length = m_isoPacketLength[isoPacket];
        processedBytes = m_totalProcessedBytesSoFar[isoPacket];
    }
    WdfSpinLockRelease(m_spinLock);
    return ready;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG
TransferObject::GetNumberOfPacketsInThisIrp()
{
    ASSERT(m_urb != nullptr);

    return m_urb->UrbIsochronousTransfer.NumberOfPackets;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG TransferObject::GetStartFrameInThisIrp()
{
    ASSERT(m_urb != nullptr);

    return m_urb->UrbIsochronousTransfer.StartFrame;
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONGLONG
TransferObject::GetQPCPosition()
{
    PAGED_CODE();
    return m_qpcPosition;
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONGLONG
TransferObject::GetPeriodQPCPosition()
{
    PAGED_CODE();
    return m_periodQPCPosition;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONGLONG
TransferObject::CalculateEstimatedQPCPosition(
    ULONG bytesCopiedUpToBoundary
)
{
    WdfSpinLockAcquire(m_spinLock);
    ULONG     transferredBytesInThisIrp = m_transferredBytesInThisIrp;
    ULONGLONG qpcPosition = m_qpcPosition;
    ULONGLONG periodQPCPosition = m_periodQPCPosition;
    ULONGLONG estimatedQPCPosition = qpcPosition;

    if (transferredBytesInThisIrp != 0)
    {
        estimatedQPCPosition += ((periodQPCPosition * bytesCopiedUpToBoundary) / transferredBytesInThisIrp);
    }
    WdfSpinLockRelease(m_spinLock);

    if (transferredBytesInThisIrp == 0)
    {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, "Skipping QPC position estimation: transferred byte count is zero");
    }
    else
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " %llu + (%llu * %u) / %u = %llu", qpcPosition, periodQPCPosition, bytesCopiedUpToBoundary, transferredBytesInThisIrp, estimatedQPCPosition);
    }

    return estimatedQPCPosition;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void TransferObject::SetLockDelayCount(
    _In_ ULONG lockDelayCount
)
{
    PAGED_CODE();

    m_lockDelayCount = lockDelayCount;

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - lock delay count = %u", m_lockDelayCount);
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG TransferObject::GetLockDelayCount()
{
    return m_lockDelayCount;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool TransferObject::DecrementLockDelayCount()
{
    bool isLockDelay = false;

    if (m_lockDelayCount != 0)
    {
        --m_lockDelayCount;
        isLockDelay = true;
    }
    return isLockDelay;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void TransferObject::DebugReport()
{
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");
    // WdfSpinLockAcquire(m_spinLock);

    if (m_urb != nullptr)
    {
        USBD_STATUS usbdStatus = m_urb->UrbHeader.Status;
        if (!USBD_SUCCESS(usbdStatus))
        {
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.Hdr.Length           = %u", m_index, m_urb->UrbIsochronousTransfer.Hdr.Length);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.Hdr.Function         = %u", m_index, m_urb->UrbIsochronousTransfer.Hdr.Function);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.Hdr.Status           = 0x%x (%!STATUS!)", m_index, m_urb->UrbIsochronousTransfer.Hdr.Status, m_urb->UrbIsochronousTransfer.Hdr.Status);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.Hdr.UsbdDeviceHandle = %p", m_index, m_urb->UrbIsochronousTransfer.Hdr.UsbdDeviceHandle);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.Hdr.UsbdFlags        = 0x%x", m_index, m_urb->UrbIsochronousTransfer.Hdr.UsbdFlags);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.PipeHandle           = %p", m_index, m_urb->UrbIsochronousTransfer.PipeHandle);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.TransferFlags        = 0x%x", m_index, m_urb->UrbIsochronousTransfer.TransferFlags);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.TransferBufferLength = %u", m_index, m_urb->UrbIsochronousTransfer.TransferBufferLength);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.TransferBuffer       = %p", m_index, m_urb->UrbIsochronousTransfer.TransferBuffer);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.TransferBufferMDL    = %p", m_index, m_urb->UrbIsochronousTransfer.TransferBufferMDL);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.UrbLink              = %p", m_index, m_urb->UrbIsochronousTransfer.UrbLink);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.StartFrame           = %u", m_index, m_urb->UrbIsochronousTransfer.StartFrame);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.NumberOfPackets      = %u", m_index, m_urb->UrbIsochronousTransfer.NumberOfPackets);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.ErrorCount           = %u", m_index, m_urb->UrbIsochronousTransfer.ErrorCount);

            for (ULONG i = 0; i < m_urb->UrbIsochronousTransfer.NumberOfPackets; ++i)
            {
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.IsoPacket[%d].Offset = %u", m_index, i, m_urb->UrbIsochronousTransfer.IsoPacket[i].Offset);
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.IsoPacket[%d].Length = %u", m_index, i, m_urb->UrbIsochronousTransfer.IsoPacket[i].Length);
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - [%u] UrbIsochronousTransfer.IsoPacket[%d].Status = 0x%x (%!STATUS!)", m_index, i, m_urb->UrbIsochronousTransfer.IsoPacket[i].Status, m_urb->UrbIsochronousTransfer.IsoPacket[i].Status);
            }
        }
    }
    // WdfSpinLockRelease(m_spinLock);
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
VOID TransferObject::EvtWorkItemFunction(
    WDFWORKITEM workItem
)
{
    PWORK_ITEM_CONTEXT workItemContext = GetWorkItemContext(workItem);
    ASSERT(workItemContext != nullptr);

    WdfSpinLockAcquire(workItemContext->SpinLock);
    LONG                     counter = workItemContext->Counter;
    TransferObject *         transferObject = workItemContext->TransferObject;
    StreamObject *           streamObject = workItemContext->StreamObject;
    AudioIsochronousEngine * audioIsochronousEngine = workItemContext->AudioIsochronousEngine;

    workItemContext->TransferObject = nullptr;
    workItemContext->StreamObject = nullptr;
    workItemContext->AudioIsochronousEngine = nullptr;
    workItemContext->Counter = 0;
    WdfSpinLockRelease(workItemContext->SpinLock);

    for (LONG i = 0; i < counter; i++)
    {
        if (transferObject != nullptr)
        {
            transferObject->Release();
        }

        if (streamObject != nullptr)
        {
            streamObject->Release();
        }

        if (audioIsochronousEngine != nullptr)
        {
            audioIsochronousEngine->Release();
        }
    }

    if (streamObject != nullptr)
    {
        for (LONG i = 0; i < counter; i++)
        {
            streamObject->DecrementPendingRequests();
        }
    }
    else
    {
        ASSERT(counter == 0);
    }
}
