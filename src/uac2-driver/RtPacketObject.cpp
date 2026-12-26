// Copyright (c) Yamaha Corporation.
// Licensed under the MIT License
// ============================================================================
// This is part of the Microsoft Low-Latency Audio driver project.
// Further information: https://aka.ms/asio
// ============================================================================

/*++

Module Name:

    RtPacketObject.cpp

Abstract:

    Implement a class to handle RtPacket processing.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "Device.h"
#include "Public.h"
#include "Common.h"
#include "USBAudio.h"
#include "RtPacketObject.h"
#include "ContiguousMemory.h"
#include "TransferObject.h"
#include "StreamEngine.h"
#include "AudioIsochronousEngine.h"

#ifndef __INTELLISENSE__
#include "RtPacketObject.tmh"
#endif

#if !defined(STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
#define STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT \
    DEFINE_WAVEFORMATEX_GUID(WAVE_FORMAT_IEEE_FLOAT)
DEFINE_GUIDSTRUCT("00000003-0000-0010-8000-00aa00389b71", KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
#define KSDATAFORMAT_SUBTYPE_IEEE_FLOAT DEFINE_GUIDNAMED(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
#endif

_Use_decl_annotations_
PAGED_CODE_SEG
RtPacketObject * RtPacketObject::Create(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine
)
{
    PAGED_CODE();

    RtPacketObject * rtPacketObject = new (POOL_FLAG_NON_PAGED, DRIVER_TAG) RtPacketObject(deviceContext, audioIsochronousEngine);

    if ((rtPacketObject != nullptr) && (rtPacketObject->m_rtPacketLock == nullptr))
    {
        // The wait lock failed to initialize (see RtPacketObject::RtPacketObject); the object is unusable.
        delete rtPacketObject;
        rtPacketObject = nullptr;
    }

    return rtPacketObject;
}

_Use_decl_annotations_
PAGED_CODE_SEG
RtPacketObject::RtPacketObject(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine
)
    : m_deviceContext(deviceContext), m_audioIsochronousEngine(audioIsochronousEngine)

{
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS              status;

    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    KeInitializeSpinLock(&m_capturePositionLock);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = deviceContext->Device;
    status = WdfWaitLockCreate(&attributes, &m_rtPacketLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "WdfWaitLockCreate failed %!STATUS!", status);
        m_rtPacketLock = nullptr;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
RtPacketObject::~RtPacketObject()
{
    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (m_inputWaveFormat)
    {
        ExFreePoolWithTag(m_inputWaveFormat, DRIVER_TAG);
        m_inputWaveFormat = nullptr;
    }

    if (m_outputWaveFormat)
    {
        ExFreePoolWithTag(m_outputWaveFormat, DRIVER_TAG);
        m_outputWaveFormat = nullptr;
    }

    if (m_inputRtPacketInfoMemory != nullptr)
    {
        WdfObjectDelete(m_inputRtPacketInfoMemory);
        m_inputRtPacketInfoMemory = nullptr;
    }

    if (m_outputRtPacketInfoMemory != nullptr)
    {
        WdfObjectDelete(m_outputRtPacketInfoMemory);
        m_outputRtPacketInfoMemory = nullptr;
    }
    m_inputRtPacketInfo = m_outputRtPacketInfo = nullptr;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::SetDataFormat(
    bool          isInput,
    ACXDATAFORMAT dataFormat
)
{
    PAGED_CODE();
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    RETURN_NTSTATUS_IF_TRUE(dataFormat == nullptr, STATUS_INVALID_PARAMETER);
    RETURN_NTSTATUS_IF_TRUE(!IsEqualGUID(KSDATAFORMAT_TYPE_AUDIO, AcxDataFormatGetMajorFormat(dataFormat)), STATUS_INVALID_PARAMETER);

    // KsDataFormat* ksDataFormat = AcxDataFormatGetKsDataFormat(dataFormat);
    GUID subFormat = AcxDataFormatGetSubFormat(dataFormat);

    PWAVEFORMATEX &                waveFormat = isInput ? m_inputWaveFormat : m_outputWaveFormat;
    PWAVEFORMATEX                  waveFormatEx = static_cast<PWAVEFORMATEX>(AcxDataFormatGetWaveFormatEx(dataFormat));
    PWAVEFORMATEXTENSIBLE          waveFormatExtensible = static_cast<PWAVEFORMATEXTENSIBLE>(AcxDataFormatGetWaveFormatExtensible(dataFormat));
    PWAVEFORMATEXTENSIBLE_IEC61937 waveFormatExtensibleIEC61937 = static_cast<PWAVEFORMATEXTENSIBLE_IEC61937>(AcxDataFormatGetWaveFormatExtensibleIec61937(dataFormat));
    ULONG                          avgBytesPerSec = 0;
    ULONG                          bytesPerSample = 0;

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - waveFormatEx = %p, waveFormatExtensible = %p, waveFormatExtensibleIEC61937 = %p", waveFormatEx, waveFormatExtensible, waveFormatExtensibleIEC61937);

    if (waveFormatExtensibleIEC61937)
    {
        bytesPerSample = waveFormatExtensibleIEC61937->FormatExt.Format.wBitsPerSample / 8;
        avgBytesPerSec = waveFormatExtensibleIEC61937->FormatExt.Format.nAvgBytesPerSec;
    }
    else if (waveFormatExtensible)
    {
        bytesPerSample = waveFormatExtensible->Format.wBitsPerSample / 8;
        avgBytesPerSec = waveFormatExtensible->Format.nAvgBytesPerSec;
    }
    else if (waveFormatEx)
    {
        bytesPerSample = waveFormatEx->wBitsPerSample / 8;
        avgBytesPerSec = waveFormatEx->nAvgBytesPerSec;
    }

    if (isInput)
    {
        m_inputBytesPerSample = bytesPerSample;
        m_inputAvgBytesPerSec = avgBytesPerSec;
    }
    else
    {
        m_outputBytesPerSample = bytesPerSample;
        m_outputAvgBytesPerSec = avgBytesPerSec;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - waveFormatEx = %p, waveFormatExtensible = %p, waveFormatExtensibleIEC61937 = %p", waveFormatEx, waveFormatExtensible, waveFormatExtensibleIEC61937);
    if (waveFormatEx)
    {
        // Free the previously allocated waveformat
        if (waveFormat)
        {
            ExFreePoolWithTag(waveFormat, DRIVER_TAG);
        }

        waveFormat = (PWAVEFORMATEX)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            (waveFormatEx->wFormatTag == WAVE_FORMAT_PCM) ? sizeof(PCMWAVEFORMAT) : sizeof(WAVEFORMATEX) + waveFormatEx->cbSize,
            DRIVER_TAG
        );

        if (waveFormat)
        {
            RtlCopyMemory(waveFormat, waveFormatEx, (waveFormatEx->wFormatTag == WAVE_FORMAT_PCM) ? sizeof(PCMWAVEFORMAT) : sizeof(WAVEFORMATEX) + waveFormatEx->cbSize);
            // m_channels = AcxDataFormatGetChannelsCount(dataFormat);

            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - wFormatTag      = 0x%x", waveFormat->wFormatTag);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - nChannels       = %d  ", waveFormat->nChannels);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - nSamplesPerSec  = %d  ", waveFormat->nSamplesPerSec);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - nAvgBytesPerSec = %d  ", waveFormat->nAvgBytesPerSec);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - nBlockAlign     = %d  ", waveFormat->nBlockAlign);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - wBitsPerSample  = %d  ", waveFormat->wBitsPerSample);
            status = STATUS_SUCCESS;
        }
        else
        {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DRIVER, "%!FUNC! Exit %!STATUS!", status);

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void RtPacketObject::ResetInternal(
    bool  isInput,
    ULONG deviceIndex
)
{
    RT_PACKET_INFO * rtPacketInfo = nullptr;
    ULONG            numOfDevices = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (isInput)
    {
        rtPacketInfo = m_inputRtPacketInfo;
        numOfDevices = m_numOfInputDevices;
    }
    else
    {
        rtPacketInfo = m_outputRtPacketInfo;
        numOfDevices = m_numOfOutputDevices;
    }

    if (deviceIndex < numOfDevices)
    {
        InterlockedExchange64((LONG64 *)&rtPacketInfo[deviceIndex].RtPacketEstimatedPosition, 0);
        InterlockedExchange64((LONG64 *)&rtPacketInfo[deviceIndex].LastPacketStartQpcPosition, 0);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - index, estimatedQPCPosition, lastPacketStartQpcPosition, %d, %llu, %llu", deviceIndex, rtPacketInfo[deviceIndex].RtPacketEstimatedPosition, rtPacketInfo[deviceIndex].LastPacketStartQpcPosition);
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void RtPacketObject::ResetInternal(
    bool isInput
)
{
    ULONG numOfDevices = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (isInput)
    {
        numOfDevices = m_numOfInputDevices;
    }
    else
    {
        numOfDevices = m_numOfOutputDevices;
    }

    for (ULONG deviceIndex = 0; deviceIndex < numOfDevices; deviceIndex++)
    {
        ResetInternal(isInput, deviceIndex);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
void RtPacketObject::Pause(
    bool pauseInput,
    bool pauseOutput
)
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    auto pause = [](RT_PACKET_INFO *& rtPacketInfo, ULONG numOfDevices) noexcept -> void {
        if ((rtPacketInfo == nullptr) || (numOfDevices == 0))
        {
            return;
        }
        for (ULONG deviceIndex = 0; deviceIndex < numOfDevices; deviceIndex++)
        {
            rtPacketInfo[deviceIndex].Pause = true;
            for (ULONG packet = 0; packet < rtPacketInfo[deviceIndex].RtPacketsCount; packet++)
            {
                if ((rtPacketInfo[deviceIndex].RtPackets[packet] != nullptr) && (rtPacketInfo[deviceIndex].RtPacketSize != 0))
                {
                    RtlZeroMemory(rtPacketInfo[deviceIndex].RtPackets[packet], rtPacketInfo[deviceIndex].RtPacketSize);
                }
            }
        }
    };

    WdfWaitLockAcquire(m_rtPacketLock, nullptr);

    if (pauseInput)
    {
        pause(m_inputRtPacketInfo, m_numOfInputDevices);
    }
    if (pauseOutput)
    {
        pause(m_outputRtPacketInfo, m_numOfOutputDevices);
    }

    WdfWaitLockRelease(m_rtPacketLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void RtPacketObject::Resume(
    bool  isInput,
    ULONG deviceIndex
)
{
    RT_PACKET_INFO * rtPacketInfo = nullptr;
    ULONG            numOfDevices = 0;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (isInput)
    {
        rtPacketInfo = m_inputRtPacketInfo;
        numOfDevices = m_numOfInputDevices;
    }
    else
    {
        rtPacketInfo = m_outputRtPacketInfo;
        numOfDevices = m_numOfOutputDevices;
    }

    if (deviceIndex < numOfDevices)
    {
        rtPacketInfo[deviceIndex].Pause = false;
    }
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void RtPacketObject::FeedOutputWriteBytes(
    ULONG /* ulByteCount */
)
{
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::SetRtPackets(
    bool    isInput,
    ULONG   deviceIndex,
    PVOID * rtPackets,
    ULONG   rtPacketsCount,
    ULONG   rtPacketSize,
    ULONG   channel,
    ULONG   numOfChannelsPerDevice
)
{
    NTSTATUS         status = STATUS_SUCCESS;
    RT_PACKET_INFO * rtPacketInfo = nullptr;
    ULONG            numOfDevices = 0;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, %s, rtPacketsCount = %d, rtPacketSize = %d", isInput ? "Input" : "Output", rtPacketsCount, rtPacketSize);

    if (isInput)
    {
        rtPacketInfo = m_inputRtPacketInfo;
        numOfDevices = m_numOfInputDevices;
    }
    else
    {
        rtPacketInfo = m_outputRtPacketInfo;
        numOfDevices = m_numOfOutputDevices;
    }

    RETURN_NTSTATUS_IF_TRUE(deviceIndex >= numOfDevices, STATUS_INVALID_PARAMETER);

    WdfWaitLockAcquire(m_rtPacketLock, nullptr);

    if (rtPacketInfo[deviceIndex].RtPackets != nullptr)
    {
        WdfWaitLockRelease(m_rtPacketLock);
        RETURN_NTSTATUS_IF_TRUE(TRUE, STATUS_INVALID_DEVICE_STATE);
    }

    rtPacketInfo[deviceIndex].RtPackets = rtPackets;
    rtPacketInfo[deviceIndex].RtPacketsCount = rtPacketsCount;
    rtPacketInfo[deviceIndex].RtPacketSize = rtPacketSize;
    rtPacketInfo[deviceIndex].UsbChannel = channel;
    rtPacketInfo[deviceIndex].Channels = numOfChannelsPerDevice;

    // The new owner starts from the first packet. This is done here, once the slot is claimed, and not
    // when a stream is created, so that a stream created while another one holds the slot can't move
    // the running stream's packet position.
    ResetInternal(isInput, deviceIndex);
    ResetCurrentPacket(isInput, deviceIndex);

    WdfWaitLockRelease(m_rtPacketLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DRIVER, "%!FUNC! Exit %!STATUS!", status);

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void RtPacketObject::UnsetRtPackets(
    bool    isInput,
    ULONG   deviceIndex,
    PVOID * rtPackets
)
{
    RT_PACKET_INFO * rtPacketInfo = nullptr;
    ULONG            numOfDevices = 0;

    PAGED_CODE();

    if (isInput)
    {
        rtPacketInfo = m_inputRtPacketInfo;
        numOfDevices = m_numOfInputDevices;
    }
    else
    {
        rtPacketInfo = m_outputRtPacketInfo;
        numOfDevices = m_numOfOutputDevices;
    }

    if (deviceIndex < numOfDevices)
    {
        // Clear the slot only if it holds this stream's packets. A stream whose registration failed,
        // because another stream already holds the slot, must not detach that stream's packets.
        WdfWaitLockAcquire(m_rtPacketLock, nullptr);
        if (rtPacketInfo[deviceIndex].RtPackets == rtPackets)
        {
            rtPacketInfo[deviceIndex].RtPackets = nullptr;
            rtPacketInfo[deviceIndex].RtPacketsCount = 0;
            rtPacketInfo[deviceIndex].RtPacketSize = 0;
        }
        WdfWaitLockRelease(m_rtPacketLock);
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::CopyFromRtPacketToOutputData(
    ULONG            deviceIndex,
    PUCHAR           buffer,
    ULONG            length,
    ULONG            totalProcessedBytesSoFar,
    TransferObject * transferObject,
    ULONG            usbBytesPerSample,
    ULONG /* usbValidBitsPerSample */,
    ULONG usbChannels
)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG    bytesCopiedSrcData = 0;
    ULONG    bytesCopiedSrcDataUpToBoundary = 0;
    ULONG    bytesCopiedDstData = 0;
    ULONG    bytesCopiedUpToBoundary = 0;

    PAGED_CODE();

    RETURN_NTSTATUS_IF_TRUE_ACTION(deviceIndex >= m_numOfOutputDevices, status = STATUS_INVALID_PARAMETER, status);

    RT_PACKET_INFO * rtPacketInfo = &(m_outputRtPacketInfo[deviceIndex]);

    WdfWaitLockAcquire(m_rtPacketLock, nullptr);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, RtPacketPosition, rtPacketSize, rtPacketsCount = %llu, %u, %u", rtPacketInfo->RtPacketPosition, rtPacketInfo->RtPacketSize, rtPacketInfo->RtPacketsCount);

    ASSERT(buffer != nullptr);
    ASSERT(length != 0);
    ASSERT(transferObject != nullptr);
    ASSERT(m_deviceContext != nullptr);
    ASSERT(m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) != nullptr);
    ASSERT(transferObject->GetTransferredBytesInThisIrp() != 0);
    ASSERT(((rtPacketInfo->RtPackets == nullptr) && (rtPacketInfo->RtPacketsCount == 0) && (rtPacketInfo->RtPacketSize == 0)) || ((rtPacketInfo->RtPackets != nullptr) && (rtPacketInfo->RtPacketsCount != 0) && (rtPacketInfo->RtPacketSize != 0)));

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - TransferredBytesInThisIrp = %u", transferObject->GetTransferredBytesInThisIrp());
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - m_outputRtPacketInfo[deviceIndex].rtPacketSize = %u", rtPacketInfo->RtPacketSize);

    IF_TRUE_ACTION_JUMP(buffer == nullptr, status = STATUS_INVALID_PARAMETER, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(length == 0, status = STATUS_INVALID_PARAMETER, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(transferObject == nullptr, status = STATUS_INVALID_PARAMETER, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(m_deviceContext == nullptr, status = STATUS_UNSUCCESSFUL, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) == nullptr, status = STATUS_UNSUCCESSFUL, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(transferObject->GetTransferredBytesInThisIrp() == 0, status = STATUS_UNSUCCESSFUL, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP((rtPacketInfo->RtPackets == nullptr) || (rtPacketInfo->RtPacketsCount == 0), status = STATUS_SUCCESS, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(rtPacketInfo->RtPacketSize == 0, status = STATUS_UNSUCCESSFUL, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(rtPacketInfo->Pause, status = STATUS_SUCCESS, CopyFromRtPacketToOutputData_Exit);
    IF_TRUE_ACTION_JUMP((usbBytesPerSample * usbChannels) == 0, status = STATUS_UNSUCCESSFUL, CopyFromRtPacketToOutputData_Exit);

    bool fedRtPacket = false;

    //
    // Every channel advances by the same number of whole USB frames, so RtPacketPosition stays frame aligned.
    //
    ULONG frames = length / (usbBytesPerSample * usbChannels);

    switch (m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat)
    {
    case UACSampleFormat::UAC_SAMPLE_FORMAT_PCM: {
        for (ULONG acxCh = 0; acxCh < rtPacketInfo->Channels; acxCh++)
        {
            bool  copySamples = ((acxCh + rtPacketInfo->UsbChannel) < m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels);
            ULONG rtPacketIndex = (rtPacketInfo->RtPacketPosition / rtPacketInfo->RtPacketSize) % rtPacketInfo->RtPacketsCount;
            ULONG srcIndexInRtPacket = rtPacketInfo->RtPacketPosition % rtPacketInfo->RtPacketSize + acxCh * m_outputBytesPerSample;
            PBYTE srcData = (PBYTE)rtPacketInfo->RtPackets[rtPacketIndex];
            PBYTE dstData = (PBYTE)buffer;

            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, srcIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, srcIndexInRtPacket);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - dstData, buffer, length = %p, %p, %u", dstData, buffer, length);

            ULONG dstIndex = (acxCh + rtPacketInfo->UsbChannel) * usbBytesPerSample;
            for (ULONG frame = 0; frame < frames; frame++)
            {
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - srcIndexInRtPacket, dstIndex = %u, %u", srcIndexInRtPacket, dstIndex);
                const bool inBounds = ((dstIndex + m_outputBytesPerSample) <= length) && ((srcIndexInRtPacket + m_outputBytesPerSample) <= rtPacketInfo->RtPacketSize);

                // To accommodate differing specifications between the bytesPerSample of the device and ACX audio, the following code modifications are necessary.
                if (copySamples && inBounds)
                {
                    if (m_outputBytesPerSample == 2)
                    {
                        PSHORT outSample = (PSHORT)(dstData + dstIndex);
                        LONG   thisSample = (LONG)(*outSample) + *(PSHORT)(srcData + srcIndexInRtPacket);
                        if (thisSample > 0x7fff)
                        {
                            *outSample = 0x7fff;
                        }
                        else if (thisSample < -0x8000)
                        {
                            *outSample = -0x8000;
                        }
                        else
                        {
                            *outSample = (SHORT)thisSample;
                        }
                    }
                    else if (m_outputBytesPerSample == 3)
                    {
                        PUCHAR          outSample = (PUCHAR)(dstData + dstIndex);
                        volatile BYTE * wdmSample = (volatile BYTE *)(srcData + srcIndexInRtPacket);
                        LONG            thisSample = (LONG)((ULONG)outSample[0] + ((ULONG)outSample[1] << 8)) + ((LONG)((PCHAR)outSample)[2] << 16) + (LONG)((ULONG)wdmSample[0] + ((ULONG)wdmSample[1] << 8)) + ((LONG)((PCHAR)wdmSample)[2] << 16);
                        if (thisSample > 0x7fffff)
                        {
                            outSample[0] = 0xff;
                            outSample[1] = 0xff;
                            outSample[2] = 0x7f;
                        }
                        else if (thisSample < -0x800000)
                        {
                            outSample[0] = 0x00;
                            outSample[1] = 0x00;
                            outSample[2] = 0x80;
                        }
                        else
                        {
                            outSample[0] = ((PUCHAR)(&thisSample))[0];
                            outSample[1] = ((PUCHAR)(&thisSample))[1];
                            outSample[2] = ((PUCHAR)(&thisSample))[2];
                        }
                    }
                    else if (m_outputBytesPerSample == 4)
                    {
                        PUCHAR          outSample = (PUCHAR)(dstData + dstIndex);
                        volatile BYTE * wdmSample = (volatile BYTE *)(srcData + srcIndexInRtPacket);
                        LONGLONG        thisSample = (LONGLONG) * ((LONG *)outSample) + (LONGLONG) * ((LONG *)wdmSample);

                        if (thisSample > 0x7fffffffLL)
                        {
                            outSample[0] = 0xff;
                            outSample[1] = 0xff;
                            outSample[2] = 0xff;
                            outSample[3] = 0x7f;
                        }
                        else if (thisSample < -0x80000000LL)
                        {
                            outSample[0] = 0x00;
                            outSample[1] = 0x00;
                            outSample[2] = 0x00;
                            outSample[3] = 0x80;
                        }
                        else
                        {
                            outSample[0] = ((PUCHAR)(&thisSample))[0];
                            outSample[1] = ((PUCHAR)(&thisSample))[1];
                            outSample[2] = ((PUCHAR)(&thisSample))[2];
                            outSample[3] = ((PUCHAR)(&thisSample))[3];
                        }
                    }
                }
                dstIndex += (usbBytesPerSample * usbChannels);
                srcIndexInRtPacket += m_outputBytesPerSample * rtPacketInfo->Channels;
                bytesCopiedDstData += m_outputBytesPerSample;
                bytesCopiedSrcData += m_outputBytesPerSample;
                if (srcIndexInRtPacket >= rtPacketInfo->RtPacketSize)
                {
                    // {
                    // 	CHAR outputString[100] = "";
                    // 	sprintf_s(outputString, sizeof(outputString), "DumpByteArray rtPackets[%d]", rtPacketIndex);
                    // 	DumpByteArray(outputString, (UCHAR*)rtPacketInfo->RtPackets[rtPacketIndex], rtPacketInfo->RtPacketSize);
                    // }
                    bytesCopiedUpToBoundary = totalProcessedBytesSoFar + bytesCopiedDstData;
                    bytesCopiedSrcDataUpToBoundary = bytesCopiedSrcData;
                    fedRtPacket = true;
                    srcIndexInRtPacket = acxCh * m_outputBytesPerSample;
                    rtPacketIndex++;
                    rtPacketIndex %= rtPacketInfo->RtPacketsCount;
                    srcData = ((PBYTE)rtPacketInfo->RtPackets[rtPacketIndex]);
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, srcIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, srcIndexInRtPacket);
                }
            }
        }
    }
    break;
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEEE_FLOAT: {
        for (ULONG acxCh = 0; acxCh < rtPacketInfo->Channels; acxCh++)
        {
            bool  copySamples = ((acxCh + rtPacketInfo->UsbChannel) < m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels);
            ULONG rtPacketIndex = (rtPacketInfo->RtPacketPosition / rtPacketInfo->RtPacketSize) % rtPacketInfo->RtPacketsCount;
            ULONG srcIndexInRtPacket = rtPacketInfo->RtPacketPosition % rtPacketInfo->RtPacketSize + acxCh * m_outputBytesPerSample;
            PBYTE srcData = (PBYTE)rtPacketInfo->RtPackets[rtPacketIndex];
            PBYTE dstData = (PBYTE)buffer;

            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, srcIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, srcIndexInRtPacket);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - dstData, buffer, length = %p, %p, %u", dstData, buffer, length);

            ULONG dstIndex = (acxCh + rtPacketInfo->UsbChannel) * usbBytesPerSample;
            for (ULONG frame = 0; frame < frames; frame++)
            {
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - srcIndexInRtPacket, dstIndex = %u, %u", srcIndexInRtPacket, dstIndex);

                float * outSample = (float *)(dstData + dstIndex);
                if (copySamples && ((dstIndex + sizeof(float)) <= length) && ((srcIndexInRtPacket + sizeof(float)) <= rtPacketInfo->RtPacketSize))
                {
                    *outSample = *outSample + *(float *)(srcData + srcIndexInRtPacket);
                }

                dstIndex += (usbBytesPerSample * usbChannels);
                srcIndexInRtPacket += m_outputBytesPerSample * rtPacketInfo->Channels;
                bytesCopiedDstData += m_outputBytesPerSample;
                bytesCopiedSrcData += m_outputBytesPerSample;
                if (srcIndexInRtPacket >= rtPacketInfo->RtPacketSize)
                {
                    // {
                    // 	CHAR outputString[100] = "";
                    // 	sprintf_s(outputString, sizeof(outputString), "DumpByteArray rtPackets[%d]", rtPacketIndex);
                    // 	DumpByteArray(outputString, (UCHAR*)rtPacketInfo->RtPackets[rtPacketIndex], rtPacketInfo->RtPacketSize);
                    // }
                    bytesCopiedUpToBoundary = totalProcessedBytesSoFar + bytesCopiedDstData;
                    bytesCopiedSrcDataUpToBoundary = bytesCopiedSrcData;
                    fedRtPacket = true;
                    srcIndexInRtPacket = acxCh * m_outputBytesPerSample;
                    rtPacketIndex++;
                    rtPacketIndex %= rtPacketInfo->RtPacketsCount;
                    srcData = ((PBYTE)rtPacketInfo->RtPackets[rtPacketIndex]);
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, srcIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, srcIndexInRtPacket);
                }
            }
        }
    }
    break;
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_AC_3:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_MPEG_2_AAC_ADTS:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_DTS_I:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_DTS_II:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_DTS_III:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_TYPE_III_WMA: {
        ASSERT(usbChannels == rtPacketInfo->Channels);
        ASSERT(m_outputBytesPerSample == 2);
        ASSERT(rtPacketInfo->UsbChannel == 0);
        ULONG rtPacketIndex = (rtPacketInfo->RtPacketPosition / rtPacketInfo->RtPacketSize) % rtPacketInfo->RtPacketsCount;
        ULONG srcIndexInRtPacket = rtPacketInfo->RtPacketPosition % rtPacketInfo->RtPacketSize;
        PBYTE srcData = (PBYTE)rtPacketInfo->RtPackets[rtPacketIndex];
        PBYTE dstData = (PBYTE)buffer;

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - rtPacketIndex, srcIndexInRtPacket, %u, %u", rtPacketIndex, srcIndexInRtPacket);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - dstData, buffer, length = %p, %p, %u", dstData, buffer, length);

        if ((srcIndexInRtPacket + length) <= rtPacketInfo->RtPacketSize)
        {
            RtlCopyMemory(dstData, srcData + srcIndexInRtPacket, length);
            srcIndexInRtPacket += length;
            bytesCopiedSrcData += length;
            if (srcIndexInRtPacket == rtPacketInfo->RtPacketSize)
            {
                bytesCopiedUpToBoundary = totalProcessedBytesSoFar + length;
                bytesCopiedSrcDataUpToBoundary = bytesCopiedSrcData;
                fedRtPacket = true;
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - rtPacketIndex, srcIndexInRtPacket, %u, %u", rtPacketIndex, srcIndexInRtPacket);
            }
        }
        else
        {
            RtlCopyMemory(dstData, srcData + srcIndexInRtPacket, rtPacketInfo->RtPacketSize - srcIndexInRtPacket);
            rtPacketIndex++;
            rtPacketIndex %= rtPacketInfo->RtPacketsCount;
            bytesCopiedSrcDataUpToBoundary = rtPacketInfo->RtPacketSize - srcIndexInRtPacket;

            srcData = ((PBYTE)rtPacketInfo->RtPackets[rtPacketIndex]);
            RtlCopyMemory(dstData + (rtPacketInfo->RtPacketSize - srcIndexInRtPacket), srcData, min(length - (rtPacketInfo->RtPacketSize - srcIndexInRtPacket), rtPacketInfo->RtPacketSize));

            bytesCopiedUpToBoundary = totalProcessedBytesSoFar + (rtPacketInfo->RtPacketSize - srcIndexInRtPacket);
            srcIndexInRtPacket = length - (rtPacketInfo->RtPacketSize - srcIndexInRtPacket);
            bytesCopiedSrcData += length;
            fedRtPacket = true;
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - rtPacketIndex, srcIndexInRtPacket, %u, %u", rtPacketIndex, srcIndexInRtPacket);
        }
    }
    break;
    default:
        break;
    }

    if (rtPacketInfo->LastPacketStartQpcPosition == 0)
    {
        ULONGLONG estimatedQPCPosition = transferObject->CalculateEstimatedQPCPosition(0);
        InterlockedExchange64((LONG64 *)&rtPacketInfo->LastPacketStartQpcPosition, estimatedQPCPosition);
    }

    if (fedRtPacket)
    {
        // Calculate the time when filling is completed in RtPacket.
        // The ratio used in the calculation is based on the amount of data transferred within this URB. For output, use DST.
        ULONGLONG estimatedQPCPosition = transferObject->CalculateEstimatedQPCPosition(bytesCopiedUpToBoundary);
        InterlockedExchange64((LONG64 *)&rtPacketInfo->RtPacketEstimatedPosition, rtPacketInfo->RtPacketPosition + bytesCopiedSrcDataUpToBoundary);

        // Passing the incremented value to AcxRtStreamNotifyPacketComplete will overwrite the waveform being transferred.
        ULONGLONG completedRtPacket = (ULONG)InterlockedIncrement((PLONG)&rtPacketInfo->RtPacketCurrentPacket) - 1;
        InterlockedExchange64((LONG64 *)&rtPacketInfo->LastPacketStartQpcPosition, estimatedQPCPosition);

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - index, completedRtPacket, estimatedQPCPosition, qpcPosition, PeriodQPCPosition, bytesCopiedUpToBoundary, TransferredBytesInThisIrp, RtPacketEstimatedPosition, bytesCopiedSrcDataUpToBoundary, %d, %llu, %llu, %llu, %llu, %u, %u, %llu, %u", transferObject->GetIndex(), completedRtPacket, estimatedQPCPosition, transferObject->GetQPCPosition(), transferObject->GetPeriodQPCPosition(), bytesCopiedUpToBoundary, transferObject->GetTransferredBytesInThisIrp(), rtPacketInfo->RtPacketEstimatedPosition, bytesCopiedSrcDataUpToBoundary);

        // Tell ACX we've completed the packet.
        if ((m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex)->GetACXStream() != nullptr))
        {
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "call AcxRtStreamNotifyPacketComplete(%p, %llu, %llu)", m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex) != nullptr ? m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex)->GetACXStream() : (void *)(1), completedRtPacket, estimatedQPCPosition);
            (void)AcxRtStreamNotifyPacketComplete(m_audioIsochronousEngine->GetRenderStreamEngine(deviceIndex)->GetACXStream(), completedRtPacket, estimatedQPCPosition);
        }
    }
    InterlockedAdd64((LONG64 *)&(rtPacketInfo->RtPacketPosition), bytesCopiedSrcData);

CopyFromRtPacketToOutputData_Exit:
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit, RtPacketPosition, bytesCopiedSrcData, bytesCopiedUpToBoundary = %llu, %u, %u", rtPacketInfo->RtPacketPosition, bytesCopiedSrcData, bytesCopiedUpToBoundary);

    WdfWaitLockRelease(m_rtPacketLock);

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::CopyToRtPacketFromInputData(
    ULONG                  deviceIndex,
    PUCHAR                 buffer,
    ULONG                  length,
    ULONG                  totalProcessedBytesSoFar,
    const IsoCaptureTime & captureTime,
    ULONG                  usbBytesPerSample,
    ULONG /* usbValidBitsPerSample */,
    ULONG usbChannels
)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG    bytesCopiedDstData = 0;
    ULONG    bytesCopiedDstDataUpToBoundary = 0;
    ULONG    bytesCopiedUpToBoundary = 0;

    PAGED_CODE();

    RETURN_NTSTATUS_IF_TRUE_ACTION(deviceIndex >= m_numOfInputDevices, status = STATUS_INVALID_PARAMETER, status);

    RT_PACKET_INFO * rtPacketInfo = &(m_inputRtPacketInfo[deviceIndex]);

    WdfWaitLockAcquire(m_rtPacketLock, nullptr);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry, RtPacketPosition, rtPacketSize, rtPacketsCount = %llu, %u, %u", rtPacketInfo->RtPacketPosition, rtPacketInfo->RtPacketSize, rtPacketInfo->RtPacketsCount);

    ASSERT(buffer != nullptr);
    ASSERT(length != 0);
    ASSERT(m_deviceContext != nullptr);
    ASSERT(m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr);
    ASSERT(captureTime.Bytes != 0);
    ASSERT(((rtPacketInfo->RtPackets == nullptr) && (rtPacketInfo->RtPacketsCount == 0) && (rtPacketInfo->RtPacketSize == 0)) || ((rtPacketInfo->RtPackets != nullptr) && (rtPacketInfo->RtPacketsCount != 0) && (rtPacketInfo->RtPacketSize != 0)));

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - TransferredBytesInThisIrp = %u", captureTime.Bytes);
    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - m_inputRtPacketInfo[deviceIndex].rtPacketSize = %u", rtPacketInfo->RtPacketSize);

    IF_TRUE_ACTION_JUMP(buffer == nullptr, status = STATUS_INVALID_PARAMETER, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(length == 0, status = STATUS_INVALID_PARAMETER, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(m_deviceContext == nullptr, status = STATUS_UNSUCCESSFUL, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) == nullptr, status = STATUS_UNSUCCESSFUL, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(captureTime.Bytes == 0, status = STATUS_UNSUCCESSFUL, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP((rtPacketInfo->RtPackets == nullptr) || (rtPacketInfo->RtPacketsCount == 0), status = STATUS_SUCCESS, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(rtPacketInfo->RtPacketSize == 0, status = STATUS_UNSUCCESSFUL, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(rtPacketInfo->Pause, status = STATUS_SUCCESS, CopyToRtPacketFromInputData_Exit);
    IF_TRUE_ACTION_JUMP((usbBytesPerSample * usbChannels) == 0, status = STATUS_UNSUCCESSFUL, CopyToRtPacketFromInputData_Exit);

    bool filledRtPacket = false;

    //
    // Every channel advances by the same number of whole USB frames, so RtPacketPosition stays frame aligned.
    // A trailing partial frame from the device is dropped.
    //
    ULONG frames = length / (usbBytesPerSample * usbChannels);

    switch (m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat)
    {
    case UACSampleFormat::UAC_SAMPLE_FORMAT_PCM: {
        for (ULONG acxCh = 0; acxCh < rtPacketInfo->Channels; acxCh++)
        {
            bool  copySamples = ((acxCh + rtPacketInfo->UsbChannel) < m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.UsbChannels);
            ULONG rtPacketIndex = (rtPacketInfo->RtPacketPosition / rtPacketInfo->RtPacketSize) % rtPacketInfo->RtPacketsCount;
            ULONG dstIndexInRtPacket = rtPacketInfo->RtPacketPosition % rtPacketInfo->RtPacketSize + acxCh * m_inputBytesPerSample;
            PBYTE srcData = (PBYTE)buffer;
            PBYTE dstData = (PBYTE)rtPacketInfo->RtPackets[rtPacketIndex];

            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, dstIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, dstIndexInRtPacket);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - srcData, buffer, length = %p, %p, %u", srcData, buffer, length);

            ULONG srcIndex = (acxCh + rtPacketInfo->UsbChannel) * usbBytesPerSample;
            for (ULONG frame = 0; frame < frames; frame++)
            {
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - dstIndexInRtPacket, dstIndex = %u, %u", dstIndexInRtPacket, srcIndex);
                const bool dstInBounds = (dstIndexInRtPacket + m_inputBytesPerSample) <= rtPacketInfo->RtPacketSize;
                const bool srcInBounds = (srcIndex + m_inputBytesPerSample) <= length;

                // To accommodate differing specifications between the bytesPerSample of the device and ACX audio, the following code modifications are necessary.
                if (!dstInBounds)
                {
                    // Skip a sample that would cross the end of the RT packet.
                }
                else if (copySamples && srcInBounds)
                {
                    if (m_inputBytesPerSample == 2)
                    {
                        *(PSHORT)(dstData + dstIndexInRtPacket) = *(PSHORT)(srcData + srcIndex);
                    }
                    else if (m_inputBytesPerSample == 3)
                    {
                        *(dstData + dstIndexInRtPacket) = *(srcData + srcIndex);
                        *(dstData + dstIndexInRtPacket + 1) = *(srcData + srcIndex + 1);
                        *(dstData + dstIndexInRtPacket + 2) = *(srcData + srcIndex + 2);
                    }
                    else if (m_inputBytesPerSample == 4)
                    {
                        *((LONG *)(dstData + dstIndexInRtPacket)) = *((LONG *)(srcData + srcIndex));
                    }
                }
                else
                {
                    if (m_inputBytesPerSample == 2)
                    {
                        *(PSHORT)(dstData + dstIndexInRtPacket) = 0;
                    }
                    else if (m_inputBytesPerSample == 3)
                    {
                        *(dstData + dstIndexInRtPacket) = 0;
                        *(dstData + dstIndexInRtPacket + 1) = 0;
                        *(dstData + dstIndexInRtPacket + 2) = 0;
                    }
                    else if (m_inputBytesPerSample == 4)
                    {
                        *((LONG *)(dstData + dstIndexInRtPacket)) = 0;
                    }
                }
                srcIndex += (usbBytesPerSample * usbChannels);
                dstIndexInRtPacket += m_inputBytesPerSample * rtPacketInfo->Channels;
                bytesCopiedDstData += m_inputBytesPerSample;
                if (dstIndexInRtPacket >= rtPacketInfo->RtPacketSize)
                {
                    // The loop copies one channel at a time. The boundary is a whole frame in both formats.
                    bytesCopiedUpToBoundary = totalProcessedBytesSoFar + (frame + 1) * usbBytesPerSample * usbChannels;
                    bytesCopiedDstDataUpToBoundary = (frame + 1) * m_inputBytesPerSample * rtPacketInfo->Channels;
                    filledRtPacket = true;
                    dstIndexInRtPacket = acxCh * m_inputBytesPerSample;
                    rtPacketIndex++;
                    rtPacketIndex %= rtPacketInfo->RtPacketsCount;
                    dstData = ((PBYTE)rtPacketInfo->RtPackets[rtPacketIndex]);
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, dstIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, dstIndexInRtPacket);
                }
            }
        }
    }
    break;
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEEE_FLOAT: {
        for (ULONG acxCh = 0; acxCh < rtPacketInfo->Channels; acxCh++)
        {
            bool  copySamples = ((acxCh + rtPacketInfo->UsbChannel) < m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.UsbChannels);
            ULONG rtPacketIndex = (rtPacketInfo->RtPacketPosition / rtPacketInfo->RtPacketSize) % rtPacketInfo->RtPacketsCount;
            ULONG dstIndexInRtPacket = rtPacketInfo->RtPacketPosition % rtPacketInfo->RtPacketSize + acxCh * m_inputBytesPerSample;
            PBYTE srcData = (PBYTE)buffer;
            PBYTE dstData = (PBYTE)rtPacketInfo->RtPackets[rtPacketIndex];

            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, dstIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, dstIndexInRtPacket);
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - srcData, buffer, length = %p, %p, %u", srcData, buffer, length);
            ULONG srcIndex = (acxCh + rtPacketInfo->UsbChannel) * usbBytesPerSample;
            for (ULONG frame = 0; frame < frames; frame++)
            {
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - dstIndexInRtPacket, dstIndex = %u, %u", dstIndexInRtPacket, srcIndex);

                if ((dstIndexInRtPacket + sizeof(float)) > rtPacketInfo->RtPacketSize)
                {
                    // Skip a sample that would cross the end of the RT packet.
                }
                else if (copySamples && ((srcIndex + sizeof(float)) <= length))
                {
                    *((float *)(dstData + dstIndexInRtPacket)) = *((float *)(srcData + srcIndex));
                }
                else
                {
                    *((float *)(dstData + dstIndexInRtPacket)) = (float)0;
                }
                srcIndex += (usbBytesPerSample * usbChannels);
                dstIndexInRtPacket += m_inputBytesPerSample * rtPacketInfo->Channels;
                bytesCopiedDstData += m_inputBytesPerSample;
                if (dstIndexInRtPacket >= rtPacketInfo->RtPacketSize)
                {
                    bytesCopiedUpToBoundary = totalProcessedBytesSoFar + (frame + 1) * usbBytesPerSample * usbChannels;
                    bytesCopiedDstDataUpToBoundary = (frame + 1) * m_inputBytesPerSample * rtPacketInfo->Channels;
                    filledRtPacket = true;
                    dstIndexInRtPacket = acxCh * m_inputBytesPerSample;
                    rtPacketIndex++;
                    rtPacketIndex %= rtPacketInfo->RtPacketsCount;
                    dstData = ((PBYTE)rtPacketInfo->RtPackets[rtPacketIndex]);
                    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - acxCh, rtPacketIndex, dstIndexInRtPacket, %u, %u, %u", acxCh, rtPacketIndex, dstIndexInRtPacket);
                }
            }
        }
    }
    break;
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_AC_3:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_MPEG_2_AAC_ADTS:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_DTS_I:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_DTS_II:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEC61937_DTS_III:
    case UACSampleFormat::UAC_SAMPLE_FORMAT_TYPE_III_WMA: {
        ASSERT(usbChannels == rtPacketInfo->Channels);
        ASSERT(m_inputBytesPerSample == 2);
        ASSERT(rtPacketInfo->UsbChannel == 0);
        ULONG rtPacketIndex = (rtPacketInfo->RtPacketPosition / rtPacketInfo->RtPacketSize) % rtPacketInfo->RtPacketsCount;
        ULONG dstIndexInRtPacket = rtPacketInfo->RtPacketPosition % rtPacketInfo->RtPacketSize;
        PBYTE srcData = (PBYTE)buffer;
        PBYTE dstData = (PBYTE)rtPacketInfo->RtPackets[rtPacketIndex];

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - rtPacketIndex, dstIndexInRtPacket, %u, %u", rtPacketIndex, dstIndexInRtPacket);
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - srcData, buffer, length = %p, %p, %u", srcData, buffer, length);

        if ((dstIndexInRtPacket + length) <= rtPacketInfo->RtPacketSize)
        {
            RtlCopyMemory(dstData + dstIndexInRtPacket, srcData, length);
            dstIndexInRtPacket += length;
            bytesCopiedDstData += length;
            if (dstIndexInRtPacket == rtPacketInfo->RtPacketSize)
            {
                bytesCopiedUpToBoundary = totalProcessedBytesSoFar + length;
                bytesCopiedDstDataUpToBoundary = bytesCopiedDstData;
                filledRtPacket = true;
                TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - rtPacketIndex, dstIndexInRtPacket, %u, %u", rtPacketIndex, dstIndexInRtPacket);
            }
        }
        else
        {
            RtlCopyMemory(dstData + dstIndexInRtPacket, srcData, rtPacketInfo->RtPacketSize - dstIndexInRtPacket);
            rtPacketIndex++;
            rtPacketIndex %= rtPacketInfo->RtPacketsCount;
            bytesCopiedDstDataUpToBoundary = rtPacketInfo->RtPacketSize - dstIndexInRtPacket;

            dstData = ((PBYTE)rtPacketInfo->RtPackets[rtPacketIndex]);
            RtlCopyMemory(dstData, srcData + (rtPacketInfo->RtPacketSize - dstIndexInRtPacket), min(length - (rtPacketInfo->RtPacketSize - dstIndexInRtPacket), rtPacketInfo->RtPacketSize));

            bytesCopiedUpToBoundary = totalProcessedBytesSoFar + (rtPacketInfo->RtPacketSize - dstIndexInRtPacket);
            bytesCopiedDstData += length;
            filledRtPacket = true;
            TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - rtPacketIndex, dstIndexInRtPacket, %u, %u", rtPacketIndex, dstIndexInRtPacket);
        }
    }
    break;
    default:
        break;
    }

    ULONGLONG startQpc = InterlockedCompareExchange64((LONG64 *)&rtPacketInfo->LastPacketStartQpcPosition, 0, 0);
    if (!startQpc)
    {
        startQpc = captureTime.At(totalProcessedBytesSoFar);
        InterlockedExchange64((LONG64 *)&rtPacketInfo->LastPacketStartQpcPosition, startQpc);
    }

    if (filledRtPacket)
    {
        const ULONGLONG boundaryQpc = captureTime.At(bytesCopiedUpToBoundary);
        const ULONGLONG estimatedQPCPosition = max(startQpc, boundaryQpc);
        InterlockedExchange64((LONG64 *)&rtPacketInfo->RtPacketEstimatedPosition, rtPacketInfo->RtPacketPosition + bytesCopiedDstDataUpToBoundary);

        const ULONGLONG completedRtPacket = PublishCapturePacket(*rtPacketInfo, startQpc);
        InterlockedExchange64((LONG64 *)&rtPacketInfo->LastPacketStartQpcPosition, estimatedQPCPosition);

        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, "Capture packet %llu: start %llu, end %llu, transfer end %llu, offset %u of %u", completedRtPacket, startQpc, estimatedQPCPosition, captureTime.EndQpc, bytesCopiedUpToBoundary, captureTime.Bytes);

        // Tell ACX we've completed the packet.
        if ((m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr) && (m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetACXStream() != nullptr))
        {
            (void)AcxRtStreamNotifyPacketComplete(m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetACXStream(), completedRtPacket, estimatedQPCPosition);
            TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "call AcxRtStreamNotifyPacketComplete(%p, %llu, %llu)", m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr ? m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetACXStream() : (void *)(1), completedRtPacket, estimatedQPCPosition);
        }
        else
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "can't call AcxRtStreamNotifyPacketComplete, %p, %p", m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex), (m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex) != nullptr) ? m_audioIsochronousEngine->GetCaptureStreamEngine(deviceIndex)->GetACXStream() : nullptr);
        }
    }
    InterlockedAdd64((LONG64 *)&(rtPacketInfo->RtPacketPosition), bytesCopiedDstData);

CopyToRtPacketFromInputData_Exit:
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit, RtPacketPosition, bytesCopiedUpToBoundary, bytesCopiedDstData = %llu, %u, %u", rtPacketInfo->RtPacketPosition, bytesCopiedUpToBoundary, bytesCopiedDstData);

    WdfWaitLockRelease(m_rtPacketLock);

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::GetCurrentPacket(
    bool   isInput,
    ULONG  deviceIndex,
    PULONG currentPacket
)
{

    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    RETURN_NTSTATUS_IF_TRUE(deviceIndex >= (isInput ? m_numOfInputDevices : m_numOfOutputDevices), STATUS_INVALID_PARAMETER);

    if (isInput)
    {
        *currentPacket = (ULONG)InterlockedCompareExchange((LONG *)&m_inputRtPacketInfo[deviceIndex].RtPacketCurrentPacket, -1, -1);
    }
    else
    {
        *currentPacket = (ULONG)InterlockedCompareExchange((LONG *)&m_outputRtPacketInfo[deviceIndex].RtPacketCurrentPacket, -1, -1);

        // {
        // 	ULONG rtPacketIndex = 0;
        // 	CHAR outputString[100] = "";
        // 	sprintf_s(outputString, sizeof(outputString), "DumpByteArray SetRenderPacket rtPackets[%d]", rtPacketIndex);
        // 	DumpByteArray(outputString, (UCHAR*)m_outputRtPacketInfo[deviceIndex].rtPackets[rtPacketIndex], m_outputRtPacketInfo[deviceIndex].rtPacketSize);
        // }

        // {
        // 	ULONG rtPacketIndex = 1;
        // 	CHAR outputString[100] = "";
        // 	sprintf_s(outputString, sizeof(outputString), "DumpByteArray SetRenderPacket rtPackets[%d]", rtPacketIndex);
        // 	DumpByteArray(outputString, (UCHAR*)m_outputRtPacketInfo[deviceIndex].rtPackets[rtPacketIndex], m_outputRtPacketInfo[deviceIndex].rtPacketSize);
        // }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - deviceIndex, *currentPacket = %u, %u", deviceIndex, *currentPacket);
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
ULONG RtPacketObject::PublishCapturePacket(
    RT_PACKET_INFO & packet,
    ULONGLONG        startQpc
)
{
    // ACX can query the pair during notification, while the mixer holds m_rtPacketLock.
    KIRQL irql;
    KeAcquireSpinLock(&m_capturePositionLock, &irql);
    packet.CompletedCaptureStartQpc = startQpc;
    const ULONG completed = (ULONG)InterlockedIncrement((PLONG)&packet.RtPacketCurrentPacket) - 1;
    KeReleaseSpinLock(&m_capturePositionLock, irql);
    return completed;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
RtPacketObject::ResetCurrentPacket(
    bool  isInput,
    ULONG deviceIndex
)
{

    NTSTATUS         status = STATUS_SUCCESS;
    RT_PACKET_INFO * rtPacketInfo = nullptr;
    ULONG            numOfDevices = 0;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (isInput)
    {
        rtPacketInfo = m_inputRtPacketInfo;
        numOfDevices = m_numOfInputDevices;
    }
    else
    {
        rtPacketInfo = m_outputRtPacketInfo;
        numOfDevices = m_numOfOutputDevices;
    }
    RETURN_NTSTATUS_IF_TRUE(deviceIndex >= numOfDevices, STATUS_INVALID_PARAMETER);

    KIRQL irql;
    KeAcquireSpinLock(&m_capturePositionLock, &irql);
    InterlockedExchange((PLONG)&rtPacketInfo[deviceIndex].RtPacketCurrentPacket, 0);
    rtPacketInfo[deviceIndex].CompletedCaptureStartQpc = 0;
    KeReleaseSpinLock(&m_capturePositionLock, irql);
    InterlockedExchange64((LONG64 *)&rtPacketInfo[deviceIndex].RtPacketPosition, 0);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
NTSTATUS
RtPacketObject::GetCapturePacket(
    ULONG      deviceIndex,
    PULONG     lastCapturePacket,
    PULONGLONG qpcPacketStart
)
{

    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    RETURN_NTSTATUS_IF_TRUE(deviceIndex >= m_numOfInputDevices, STATUS_INVALID_PARAMETER);

    KIRQL irql;
    KeAcquireSpinLock(&m_capturePositionLock, &irql);
    const ULONG     completed = m_inputRtPacketInfo[deviceIndex].RtPacketCurrentPacket - 1;
    const ULONGLONG startQpc = m_inputRtPacketInfo[deviceIndex].CompletedCaptureStartQpc;
    KeReleaseSpinLock(&m_capturePositionLock, irql);
    *lastCapturePacket = completed;
    *qpcPacketStart = startQpc;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::GetPresentationPosition(
    bool       isInput,
    ULONG      deviceIndex,
    PULONGLONG positionInBlocks,
    PULONGLONG qpcPosition
)
{
    NTSTATUS         status = STATUS_SUCCESS;
    ULONGLONG        qpcPositionNow = KeQueryPerformanceCounter(nullptr).QuadPart;
    RT_PACKET_INFO * rtPacketInfo = nullptr;
    ULONG            numOfDevices;
    ULONG            bytesPerSample;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    if (isInput)
    {
        rtPacketInfo = m_inputRtPacketInfo;
        numOfDevices = m_numOfInputDevices;
        bytesPerSample = m_inputBytesPerSample;
    }
    else
    {
        rtPacketInfo = m_outputRtPacketInfo;
        numOfDevices = m_numOfOutputDevices;
        bytesPerSample = m_outputBytesPerSample;
    }

    RETURN_NTSTATUS_IF_TRUE(deviceIndex >= numOfDevices, STATUS_INVALID_PARAMETER);

    ULONG     blockAlign = (bytesPerSample * rtPacketInfo[deviceIndex].Channels);
    ULONGLONG rtPacketPosition = InterlockedCompareExchange64((LONG64 *)&rtPacketInfo[deviceIndex].RtPacketPosition, -1, -1);
    ULONGLONG lastPacketStartQpcPosition = InterlockedCompareExchange64((LONG64 *)&rtPacketInfo[deviceIndex].LastPacketStartQpcPosition, -1, -1);

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - bytesPerSample, channels, %u, %u", bytesPerSample, rtPacketInfo[deviceIndex].Channels);

    RETURN_NTSTATUS_IF_TRUE(blockAlign == 0, STATUS_UNSUCCESSFUL);

    if (lastPacketStartQpcPosition != 0ULL)
    {
        *positionInBlocks = rtPacketPosition / blockAlign;
    }
    else
    {
        *positionInBlocks = 0ULL;
    }
    *qpcPosition = qpcPositionNow;

    TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_DEVICE, " - *qpcPosition, *positionInBlocks, rtPacketPosition, blockAlign = %llu, %llu, %llu, %u", *qpcPosition, *positionInBlocks, rtPacketPosition, blockAlign);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
RtPacketObject::AssignDevices(
    ULONG numOfInputDevices,
    ULONG numOfOutputDevices
)
{
    NTSTATUS              status = STATUS_SUCCESS;
    RT_PACKET_INFO *      inputRtPacketInfo = nullptr;
    RT_PACKET_INFO *      outputRtPacketInfo = nullptr;
    WDFMEMORY             inputRtPacketInfoMemory = nullptr;
    WDFMEMORY             outputRtPacketInfoMemory = nullptr;
    WDF_OBJECT_ATTRIBUTES attributes;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Entry");

    auto assignDevicesScope = wil::scope_exit([&]() {
        if (inputRtPacketInfoMemory != nullptr)
        {
            WdfObjectDelete(inputRtPacketInfoMemory);
            inputRtPacketInfoMemory = nullptr;
            inputRtPacketInfo = nullptr;
        }

        if (outputRtPacketInfoMemory != nullptr)
        {
            WdfObjectDelete(outputRtPacketInfoMemory);
            outputRtPacketInfoMemory = nullptr;
            outputRtPacketInfo = nullptr;
        }
    });

    if (numOfInputDevices != 0)
    {
        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = m_deviceContext->Device;

        RETURN_NTSTATUS_IF_FAILED(WdfMemoryCreate(&attributes, NonPagedPoolNx, DRIVER_TAG, sizeof(RT_PACKET_INFO) * numOfInputDevices, &inputRtPacketInfoMemory, (PVOID *)&inputRtPacketInfo));
        RtlZeroMemory(inputRtPacketInfo, sizeof(RT_PACKET_INFO) * numOfInputDevices);
    }

    if (numOfOutputDevices != 0)
    {
        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = m_deviceContext->Device;

        RETURN_NTSTATUS_IF_FAILED(WdfMemoryCreate(&attributes, NonPagedPoolNx, DRIVER_TAG, sizeof(RT_PACKET_INFO) * numOfOutputDevices, &outputRtPacketInfoMemory, (PVOID *)&outputRtPacketInfo));
        RtlZeroMemory(outputRtPacketInfo, sizeof(RT_PACKET_INFO) * numOfOutputDevices);
    }

    m_inputRtPacketInfo = inputRtPacketInfo;
    m_outputRtPacketInfo = outputRtPacketInfo;

    m_inputRtPacketInfoMemory = inputRtPacketInfoMemory;
    m_outputRtPacketInfoMemory = outputRtPacketInfoMemory;

    inputRtPacketInfo = outputRtPacketInfo = nullptr;
    inputRtPacketInfoMemory = outputRtPacketInfoMemory = nullptr;

    if ((m_numOfInputDevices == 0) && (numOfInputDevices != 0))
    {
        m_numOfInputDevices = numOfInputDevices;
    }

    if ((m_numOfOutputDevices == 0) && (numOfOutputDevices != 0))
    {
        m_numOfOutputDevices = numOfOutputDevices;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DRIVER, "%!FUNC! Exit %!STATUS!", status);

    return status;
}
