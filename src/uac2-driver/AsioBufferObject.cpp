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

    AsioBufferObject.h

Abstract:

    Implement a class for controlling ASIO objects.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "Device.h"
#include "Public.h"
#include "Common.h"
#include "ErrorStatistics.h"
#include "AsioBufferObject.h"
#include "USBAudioDataFormat.h"
#include "AudioIsochronousEngine.h"

#ifndef __INTELLISENSE__
#include "AsioBufferObject.tmh"
#endif

_Use_decl_annotations_
PAGED_CODE_SEG
AsioBufferObject * AsioBufferObject::Create(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine
)
{
    PAGED_CODE();

    return new (POOL_FLAG_NON_PAGED, DRIVER_TAG) AsioBufferObject(deviceContext, audioIsochronousEngine);
}

_Use_decl_annotations_
PAGED_CODE_SEG
AsioBufferObject::AsioBufferObject(
    PDEVICE_CONTEXT          deviceContext,
    AudioIsochronousEngine * audioIsochronousEngine
)
    : m_deviceContext(deviceContext), m_audioIsochronousEngine(audioIsochronousEngine)
{
    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry");

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
AsioBufferObject::~AsioBufferObject()
{
    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry");

    ASSERT(m_playHeader == nullptr);
    ASSERT(m_recHeader == nullptr);

    UnsetBuffer();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
AsioBufferObject::LockAndGetSystemAddress(
    bool    isDriverWritable,
    PVOID   virtualAddress,
    ULONG   length,
    PMDL &  mdl,
    bool &  isLocked,
    PVOID & systemAddress
)
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry, isDriverWritable = %!bool!", isDriverWritable);

    mdl = nullptr;
    isLocked = false;
    systemAddress = nullptr;

    auto lockAndGetSystemAddressScope = wil::scope_exit([&]() {
        if (!NT_SUCCESS(status) && (status != STATUS_DEVICE_BUSY))
        {
            if (isLocked)
            {
                MmUnlockPages(mdl);
                isLocked = false;
            }
            if (mdl != nullptr)
            {
                IoFreeMdl(mdl);
                mdl = nullptr;
            }
            systemAddress = nullptr;
        }
    });

    //
    // MM_USER_PROBE_ADDRESS is not documented in the WDK.
    // Therefore, EvtUSBAudioAcxDriverSetAsioBuffer validates that the request  originates from UserMode by checking IRP::RequestorMode before calling this function.
    //
    mdl = IoAllocateMdl(virtualAddress, length, FALSE, FALSE, nullptr);
    if (mdl == nullptr)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "failed to allocate MDL for %s buffer", isDriverWritable ? "writable" : "readonly");
        status = STATUS_INSUFFICIENT_RESOURCES;
        return status;
    }

    __try
    {
        MmProbeAndLockPages(mdl, UserMode, isDriverWritable ? IoModifyAccess /* IoWriteAccess */ : IoReadAccess);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "failed to lock MDL for %s buffer", isDriverWritable ? "writable" : "readonly");
    }
    RETURN_NTSTATUS_IF_FAILED(status);
    isLocked = true;

    systemAddress = MmGetSystemAddressForMdlSafe(mdl, LowPagePriority | MdlMappingNoExecute);
    if (systemAddress == nullptr)
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "failed to get system address for %s buffer", isDriverWritable ? "writable" : "readonly");
        status = STATUS_INSUFFICIENT_RESOURCES;
        return status;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit %!STATUS!", status);

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::UnlockAndFreeSystemAddress(
    PMDL &  mdl,
    bool &  isLocked,
    PVOID & systemAddress
)
{
    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry");

    if (isLocked)
    {
        MmUnlockPages(mdl);
        isLocked = false;
    }
    if (mdl != nullptr)
    {
        IoFreeMdl(mdl);
        mdl = nullptr;
    }
    systemAddress = nullptr;

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit");
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
AsioBufferObject::SetBuffer(
    bool  is32bitProcess,
    ULONG recBufferLength,
    PBYTE recBuffer,
    ULONG recBufferOffset,
    ULONG playBufferLength,
    PBYTE playBuffer,
    ULONG playBufferOffset
)
{
    PAGED_CODE();
    NTSTATUS                    status = STATUS_SUCCESS;
    PVOID                       systemAddress = nullptr;
    UAC_ASIO_PLAY_BUFFER_HEADER playBufferHeader{};
    UAC_ASIO_REC_BUFFER_HEADER  recBufferHeader{};

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry");
    //    WdfWaitLockAcquire(m_deviceContext->StreamWaitLock, nullptr);

    auto setBufferScope = wil::scope_exit([&]() {
        if (!NT_SUCCESS(status) && (status != STATUS_DEVICE_BUSY))
        {
            UnsetBuffer();
        }
    });

    RETURN_NTSTATUS_IF_TRUE_ACTION(recBufferLength == 0, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferLength == 0, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(recBuffer == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBuffer == nullptr, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferLength < playBufferOffset, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(recBufferLength < recBufferOffset, status = STATUS_INVALID_PARAMETER, status);

    const ULONG actualPlayBufferLength = playBufferLength - playBufferOffset;
    const ULONG actualRecBufferLength = recBufferLength - recBufferOffset;

    RETURN_NTSTATUS_IF_TRUE_ACTION(actualPlayBufferLength < sizeof(UAC_ASIO_PLAY_BUFFER_HEADER), status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(actualRecBufferLength < sizeof(UAC_ASIO_REC_BUFFER_HEADER), status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_recMdlLocked, status = STATUS_DEVICE_BUSY, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(m_playMdlLocked, status = STATUS_DEVICE_BUSY, status);

    status = LockAndGetSystemAddress(true, playBuffer + playBufferOffset, actualPlayBufferLength, m_playMdl, m_playMdlLocked, systemAddress);
    RETURN_NTSTATUS_IF_FAILED(status);

    RtlCopyMemory(&playBufferHeader, systemAddress, sizeof(playBufferHeader));

    m_playHeader = static_cast<PUAC_ASIO_PLAY_BUFFER_HEADER>(systemAddress);

    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferHeader.HeaderLength != sizeof(UAC_ASIO_PLAY_BUFFER_HEADER), status = STATUS_INVALID_BUFFER_SIZE, status);

    m_playBuffer = static_cast<PBYTE>(systemAddress) + playBufferHeader.HeaderLength;
    m_playBufferSize = actualPlayBufferLength - playBufferHeader.HeaderLength;

    RETURN_NTSTATUS_IF_TRUE_ACTION((playBufferHeader.Is32bitProcess != 0) ^ is32bitProcess, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferHeader.AsioDriverVersion != UAC_ASIO_DRIVER_VERSION, status = STATUS_REVISION_MISMATCH, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferHeader.PlayChannels > UAC_MAX_ASIO_CHANNELS, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferHeader.RecChannels > UAC_MAX_ASIO_CHANNELS, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION((playBufferHeader.RecChannels < UAC_MIN_ASIO_CHANNELS) && (playBufferHeader.PlayChannels < UAC_MIN_ASIO_CHANNELS), status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferHeader.PeriodSamples > UAC_MAX_ASIO_PERIOD_SAMPLES, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION(playBufferHeader.PeriodSamples < UAC_MIN_ASIO_PERIOD_SAMPLES, status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION((playBufferHeader.RecChannels > m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.InputAsioChannels) || (playBufferHeader.PlayChannels > m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.OutputAsioChannels), status = STATUS_INVALID_PARAMETER, status);
    RETURN_NTSTATUS_IF_TRUE_ACTION((m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat != UACSampleFormat::UAC_SAMPLE_FORMAT_PCM && m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat != UACSampleFormat::UAC_SAMPLE_FORMAT_IEEE_FLOAT), status = STATUS_NO_MATCH, status);

    systemAddress = nullptr;
    status = LockAndGetSystemAddress(true, recBuffer + recBufferOffset, actualRecBufferLength, m_recMdl, m_recMdlLocked, systemAddress);
    RETURN_NTSTATUS_IF_FAILED(status);

    RtlCopyMemory(&recBufferHeader, systemAddress, sizeof(recBufferHeader));

    m_recHeader = static_cast<PUAC_ASIO_REC_BUFFER_HEADER>(systemAddress);

    RETURN_NTSTATUS_IF_TRUE_ACTION(recBufferHeader.HeaderLength != sizeof(UAC_ASIO_REC_BUFFER_HEADER), status = STATUS_INVALID_BUFFER_SIZE, status);

    m_recBuffer = static_cast<PBYTE>(systemAddress) + recBufferHeader.HeaderLength;
    m_recBufferSize = actualRecBufferLength - recBufferHeader.HeaderLength;

    m_bytesPerSample = USBAudioDataFormat::ConvertSampleTypeToBytesPerSample(m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleType);
    RETURN_NTSTATUS_IF_TRUE_ACTION((m_bytesPerSample == 0) || (m_bytesPerSample > 4), status = STATUS_INVALID_DEVICE_STATE, status);

    ULONG bufferSizeBytes = playBufferHeader.PeriodSamples;

    bufferSizeBytes *= m_bytesPerSample;

    //
    // As per the ASIO specifications, double buffering is used alternately.
    // The number of samples on one side of the buffer is specified in
    // playBufferHeader.PeriodSamples, so the calculated bufferSizeBytes is
    // multiplied by 2 to indicate double buffering to derive the total size.
    //
    ULONG requiredRecBufferLength = bufferSizeBytes * 2 * playBufferHeader.RecChannels;
    ULONG requiredPlayBufferLength = bufferSizeBytes * 2 * playBufferHeader.PlayChannels;

    //
    // PlayChannelsMap and RecChannelsMap do not perform range checking
    // because they accept all 64-bit ULONGLONG values.
    //
    m_bufferPeriod = playBufferHeader.PeriodSamples;
    m_bufferLength = playBufferHeader.PeriodSamples * 2;
    m_playChannels = playBufferHeader.PlayChannels;
    m_recChannels = playBufferHeader.RecChannels;
    m_playChannelsMap = playBufferHeader.PlayChannelsMap;
    m_recChannelsMap = playBufferHeader.RecChannelsMap;
    m_recHeader->CurrentSampleRate = m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleRate;
    m_recHeader->CurrentClockSource = 0;

    const ULONG expectedPlayBufferLength = playBufferHeader.HeaderLength + requiredPlayBufferLength;
    const ULONG expectedRecBufferLength = recBufferHeader.HeaderLength + requiredRecBufferLength;

    if ((actualPlayBufferLength != expectedPlayBufferLength) || (actualRecBufferLength != expectedRecBufferLength))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "invalid buffer length, IN %u, req %u, OUT %u, req %u", actualRecBufferLength, expectedRecBufferLength, actualPlayBufferLength, expectedPlayBufferLength);
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "playHdr PeriodSamples %u, RecChannels %u, PlayChannels %u, bytesPerSample %u", playBufferHeader.PeriodSamples, playBufferHeader.RecChannels, playBufferHeader.PlayChannels, m_bytesPerSample);

        if ((actualPlayBufferLength < expectedPlayBufferLength) || (actualRecBufferLength < expectedRecBufferLength))
        {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        else
        {
            status = STATUS_INVALID_BUFFER_SIZE;
        }
        return status;
    }

    //
    // Initialize the ASIO Buffer with zeros.
    //
    RtlZeroMemory(m_playBuffer, m_playBufferSize);
    RtlZeroMemory(m_recBuffer, m_recBufferSize);

    PKEVENT tempNotificationEvent = nullptr;
#ifdef _WIN64
    if (is32bitProcess)
    {
        status = ObReferenceObjectByHandle(
            playBufferHeader.NotificationEvent.p32,
            EVENT_MODIFY_STATE,
            *ExEventObjectType,
            UserMode,
            (PVOID *)&tempNotificationEvent,
            nullptr
        );
    }
    else
    {
        status = ObReferenceObjectByHandle(
            playBufferHeader.NotificationEvent.p64,
            EVENT_MODIFY_STATE,
            *ExEventObjectType,
            UserMode,
            (PVOID *)&tempNotificationEvent,
            nullptr
        );
    }
#else // _WIN64
    status = ObReferenceObjectByHandle(
        playBufferHeader.NotificationEvent,
        EVENT_MODIFY_STATE,
        *ExEventObjectType,
        UserMode,
        (PVOID *)&tempNotificationEvent,
        nullptr
    );
#endif
    if (NT_SUCCESS(status))
    {
        m_userNotificationEvent = tempNotificationEvent;
    }
    else
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "failed to reference notification event handle");
        RETURN_NTSTATUS_IF_FAILED(status);
    }

    PKEVENT tempOutputReadyEvent = nullptr;
#ifdef _WIN64
    if (is32bitProcess)
    {
        status = ObReferenceObjectByHandle(
            playBufferHeader.OutputReadyEvent.p32,
            EVENT_MODIFY_STATE,
            *ExEventObjectType,
            UserMode,
            (PVOID *)&tempOutputReadyEvent,
            nullptr
        );
    }
    else
    {
        status = ObReferenceObjectByHandle(
            playBufferHeader.OutputReadyEvent.p64,
            EVENT_MODIFY_STATE,
            *ExEventObjectType,
            UserMode,
            (PVOID *)&tempOutputReadyEvent,
            nullptr
        );
    }
#else // _WIN64
    status = ObReferenceObjectByHandle(
        playBufferHeader.OutputReadyEvent,
        EVENT_MODIFY_STATE,
        *ExEventObjectType,
        UserMode,
        (PVOID *)&tempOutputReadyEvent,
        nullptr
    );
#endif
    if (NT_SUCCESS(status))
    {
        m_outputReadyEvent = tempOutputReadyEvent;
    }
    else
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_ASIO, "failed to reference output ready event handle");
        RETURN_NTSTATUS_IF_FAILED(status);
    }

    status = STATUS_SUCCESS;

    m_audioIsochronousEngine->SetAsioBufferPeriod(m_bufferPeriod);
    m_audioIsochronousEngine->SetAsioDriverVersion(playBufferHeader.AsioDriverVersion);

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_DEVICE, "%!FUNC! Exit");
    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
AsioBufferObject::UnsetBuffer()
{
    NTSTATUS status = STATUS_SUCCESS;
    PVOID    systemAddress = nullptr;

    PAGED_CODE();
    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry");

    m_isReady = false;
    systemAddress = m_recHeader;
    UnlockAndFreeSystemAddress(m_recMdl, m_recMdlLocked, systemAddress);
    m_recHeader = nullptr;
    m_recBuffer = nullptr;
    m_recBufferSize = 0;

    systemAddress = m_playHeader;
    UnlockAndFreeSystemAddress(m_playMdl, m_playMdlLocked, systemAddress);
    m_playHeader = nullptr;
    m_playBuffer = nullptr;
    m_playBufferSize = 0;

    if (m_outputReadyEvent != nullptr)
    {
        ObDereferenceObject(m_outputReadyEvent);
        m_outputReadyEvent = nullptr;
    }

    if (m_userNotificationEvent != nullptr)
    {
        ObDereferenceObject(m_userNotificationEvent);
        m_userNotificationEvent = nullptr;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::Clear()
{
    PAGED_CODE();

    if ((m_playBuffer != nullptr) && (m_playBufferSize != 0))
    {
        RtlZeroMemory(m_playBuffer, m_playBufferSize);
    }
    if ((m_recBuffer != nullptr) && (m_recBufferSize != 0))
    {
        RtlZeroMemory(m_recBuffer, m_recBufferSize);
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool AsioBufferObject::IsRecBufferReady() const
{
    PAGED_CODE();
    return m_isReady && (m_recHeader != nullptr) && (m_playHeader != nullptr);
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool AsioBufferObject::IsUserSpaceThreadOutputReady() const
{
    PAGED_CODE();
    ASSERT(m_recHeader != nullptr);

    if (m_recHeader == nullptr)
    {
        return false;
    }

    // Determines when a state change occurs through the user-mode ASIO driver.
    ULONG outputReady = InterlockedCompareExchange(&(m_recHeader->OutputReady), 0, 0);

    return ((outputReady & toInt(UserThreadStatuses::OutputReady)) && (outputReady & toInt(UserThreadStatuses::BufferStart)));
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool AsioBufferObject::IsInitialized() const
{
    PAGED_CODE();

    return ((m_readPosition == 0LL) && (m_writePosition == 0LL));
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONG AsioBufferObject::UpdateReadyPosition()
{
    PAGED_CODE();
    ASSERT(m_recHeader != nullptr);

    if (m_recHeader == nullptr)
    {
        return 0;
    }

    //
    // m_recHeader->ReadyBuffers is incremented using InterlockedIncrement in the user-mode ASIO driver.
    // Negative values are ignored and the result is saturated to ULONG_MAX.
    //
    LONG readyBuffers = InterlockedExchange(&m_recHeader->ReadyBuffers, 0);

    if (readyBuffers < 0)
    {
        return 0;
    }

    ULONGLONG readySamples = static_cast<ULONGLONG>(readyBuffers) * m_bufferPeriod;

    if (readySamples > ULONG_MAX)
    {
        readySamples = ULONG_MAX;
    }

    return static_cast<ULONG>(readySamples);
}

_Use_decl_annotations_
PAGED_CODE_SEG
ULONG AsioBufferObject::GetBufferPeriod() const
{
    PAGED_CODE();
    return m_bufferPeriod;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
AsioBufferObject::CopyFromAsioToOutputData(
    PUCHAR outBuffer,
    ULONG  length,
    ULONG  bytesPerBlock,
    ULONG  usbBytesPerSample
)
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry, %u, %u, %u", length, bytesPerBlock, usbBytesPerSample);

    ASSERT(outBuffer != nullptr);
    ASSERT(length != 0);
    ASSERT(m_deviceContext != nullptr);

    IF_TRUE_ACTION_JUMP(outBuffer == nullptr, status = STATUS_INVALID_PARAMETER, CopyFromAsioToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(length == 0, status = STATUS_INVALID_PARAMETER, CopyFromAsioToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(bytesPerBlock == 0, status = STATUS_INVALID_PARAMETER, CopyFromAsioToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(m_deviceContext == nullptr, status = STATUS_UNSUCCESSFUL, CopyFromAsioToOutputData_Exit);

    const ULONG samples = length / bytesPerBlock;

    IF_TRUE_ACTION_JUMP((usbBytesPerSample == 0) || (usbBytesPerSample > m_bytesPerSample), status = STATUS_INVALID_DEVICE_STATE, CopyFromAsioToOutputData_Exit);
    IF_TRUE_ACTION_JUMP(samples >= m_bufferLength, status = STATUS_INVALID_PARAMETER, CopyFromAsioToOutputData_Exit);

    const ULONG usbChannels = m_audioIsochronousEngine->GetAudioStreamPropertySet().OutputProperty.UsbChannels;

    IF_TRUE_ACTION_JUMP((static_cast<ULONGLONG>(usbChannels) * usbBytesPerSample) > bytesPerBlock, status = STATUS_INVALID_DEVICE_STATE, CopyFromAsioToOutputData_Exit);

    LONGLONG asioPosition = m_readPosition;
    m_readPosition += samples;
    const ULONG asioReadStartIndex = (ULONG)((asioPosition + m_audioIsochronousEngine->GetAudioStreamPropertySet().InternalParameters.PreSendFrames) % (m_bufferLength));
    const ULONG asioReadEndIndex = (ULONG)((asioPosition + samples + m_audioIsochronousEngine->GetAudioStreamPropertySet().InternalParameters.PreSendFrames) % (m_bufferLength));
    const ULONG asioSampleSize = m_bytesPerSample;
    const ULONG asioByteOffset = asioSampleSize - usbBytesPerSample;

    //
    // ASIO provides audio samples in a non-interleaved format. These samples
    // are converted and copied into an interleaved format suitable for USB
    // isochronous transfer.
    //
    switch (m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat)
    {
    case UACSampleFormat::UAC_SAMPLE_FORMAT_PCM: {
        for (ULONG asioCh = 0; asioCh < m_playChannels; ++asioCh)
        {
            ULONG usbCh = asioCh;
            if (usbCh >= usbChannels)
            {
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_ASIO, "ASIO OUT channel %u is not mapped", asioCh);
                continue;
            }
            ULONG samplesFirst = samples;
            if (asioReadStartIndex > asioReadEndIndex)
            {
                samplesFirst = m_bufferLength - asioReadStartIndex;
            }

            if ((m_playChannelsMap & (1ULL << asioCh)) != 0)
            {
                volatile BYTE * asioBuffer = m_playBuffer + (m_bufferLength * asioSampleSize * asioCh);
                switch (usbBytesPerSample)
                {
                case 1:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        volatile BYTE * src = &(asioBuffer[(asioReadStartIndex + index) * asioSampleSize + asioByteOffset]);
                        BYTE *          dst = &(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);

                        *dst = *src;
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        volatile BYTE * src = &(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                        BYTE *          dst = &(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);

                        *dst = *src;
                    }
                    break;
                case 2:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        *(USHORT *)&(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]) = *(USHORT *)&(asioBuffer[(asioReadStartIndex + index) * asioSampleSize + asioByteOffset]);
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        *(USHORT *)&(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]) = *(USHORT *)&(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                    }
                    break;
                case 3:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        volatile BYTE * src = &(asioBuffer[(asioReadStartIndex + index) * asioSampleSize + asioByteOffset]);
                        BYTE *          dst = &(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                        *dst++ = *src++;
                        *dst++ = *src++;
                        *dst++ = *src++;
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        volatile BYTE * src = &(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                        BYTE *          dst = &(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                        *dst++ = *src++;
                        *dst++ = *src++;
                        *dst++ = *src++;
                    }
                    break;
                case 4:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        *(ULONG *)&(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]) = *(ULONG *)&(asioBuffer[(asioReadStartIndex + index) * asioSampleSize + asioByteOffset]);
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        *(ULONG *)&(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]) = *(ULONG *)&(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                    }
                    break;
                default:
                    break; // max 32bit
                }
            }
        }
    }
    break;
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEEE_FLOAT: {
        ASSERT(usbBytesPerSample == 4);
        ASSERT(asioSampleSize == 4);
        if ((usbBytesPerSample != 4) || (asioSampleSize != 4))
        {
            break;
        }
        for (ULONG asioCh = 0; asioCh < m_playChannels; ++asioCh)
        {
            ULONG usbCh = asioCh;
            if (usbCh >= usbChannels)
            {
                // TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_ASIO, "ASIO OUT channel %u is not mapped", asioCh);
                continue;
            }
            ULONG samplesFirst = samples;
            if (asioReadStartIndex > asioReadEndIndex)
            {
                samplesFirst = m_bufferLength - asioReadStartIndex;
            }

            if ((m_playChannelsMap & (1ULL << asioCh)) != 0)
            {
                volatile BYTE * asioBuffer = m_playBuffer + (m_bufferLength * asioSampleSize * asioCh);
                for (ULONG index = 0; index < samplesFirst; ++index)
                {
                    *(float *)&(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]) = *(float *)&(asioBuffer[(asioReadStartIndex + index) * asioSampleSize + asioByteOffset]);
                }
                for (ULONG index = samplesFirst; index < samples; ++index)
                {
                    *(float *)&(outBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]) = *(float *)&(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                }
            }
        }
    }
    break;
    default:
        break;
    }

    _InterlockedExchange64((volatile LONG64 *)&m_recHeader->PlayBufferPosition, asioPosition + samples);

CopyFromAsioToOutputData_Exit:
    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
AsioBufferObject::CopyToAsioFromInputData(
    PUCHAR inBuffer,
    ULONG  length,
    ULONG  bytesPerBlock,
    ULONG  usbBytesPerSample
)
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Entry, %u, %u, %u", length, bytesPerBlock, usbBytesPerSample);

    ASSERT(inBuffer != nullptr);
    ASSERT(length != 0);
    ASSERT(m_deviceContext != nullptr);

    IF_TRUE_ACTION_JUMP(inBuffer == nullptr, status = STATUS_INVALID_PARAMETER, CopyToAsioFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(length == 0, status = STATUS_INVALID_PARAMETER, CopyToAsioFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(bytesPerBlock == 0, status = STATUS_INVALID_PARAMETER, CopyToAsioFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(m_deviceContext == nullptr, status = STATUS_UNSUCCESSFUL, CopyToAsioFromInputData_Exit);

    const ULONG samples = length / bytesPerBlock;

    IF_TRUE_ACTION_JUMP((usbBytesPerSample == 0) || (usbBytesPerSample > m_bytesPerSample), status = STATUS_INVALID_DEVICE_STATE, CopyToAsioFromInputData_Exit);
    IF_TRUE_ACTION_JUMP(samples >= m_bufferLength, status = STATUS_INVALID_PARAMETER, CopyToAsioFromInputData_Exit);

    const ULONG usbChannels = m_audioIsochronousEngine->GetAudioStreamPropertySet().InputProperty.UsbChannels;

    IF_TRUE_ACTION_JUMP((static_cast<ULONGLONG>(usbChannels) * usbBytesPerSample) > bytesPerBlock, status = STATUS_INVALID_DEVICE_STATE, CopyToAsioFromInputData_Exit);

    LONGLONG asioPosition = m_writePosition;
    m_writePosition += samples;

    const ULONG asioWriteStartIndex = (ULONG)((asioPosition) % (m_bufferLength));
    const ULONG asioWriteEndIndex = (ULONG)((asioPosition + samples) % (m_bufferLength));
    const ULONG asioSampleSize = m_bytesPerSample;
    const ULONG asioByteOffset = asioSampleSize - usbBytesPerSample;

    switch (m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.CurrentSampleFormat)
    {
    case UACSampleFormat::UAC_SAMPLE_FORMAT_PCM: {
        for (ULONG asioCh = 0; asioCh < m_recChannels; ++asioCh)
        {
            ULONG usbCh = asioCh;
            if (usbCh >= usbChannels)
            {
                // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "ASIO IN channel %u is not mapped", asioCh);
                continue;
            }
            if ((m_recChannelsMap & (1ULL << asioCh)) != 0)
            {
                ULONG samplesFirst = samples;
                PBYTE asioBuffer = (PBYTE)m_recBuffer + (m_bufferLength * asioSampleSize * asioCh);

                if (asioWriteStartIndex > asioWriteEndIndex)
                {
                    samplesFirst = m_bufferLength - asioWriteStartIndex;
                }

                // Since asioSampleSize and usbBytesPerSample are usually the same,
                // zero-clearing is not necessary. However, if asioSampleSize is larger,
                // we clear the entire buffer once.
                //
                // To improve efficiency, instead of writing zeros sparsely,
                // we use RtlZeroMemory to clear the entire buffer at once.
                if (asioSampleSize > usbBytesPerSample)
                {
                    if (asioWriteStartIndex > asioWriteEndIndex)
                    {
                        RtlZeroMemory(&(asioBuffer[asioWriteStartIndex * asioSampleSize + asioByteOffset]), samplesFirst * usbBytesPerSample);
                        RtlZeroMemory(&(asioBuffer[asioByteOffset]), (samples - samplesFirst) * usbBytesPerSample);
                    }
                    else
                    {
                        RtlZeroMemory(&(asioBuffer[asioWriteStartIndex * asioSampleSize + asioByteOffset]), samplesFirst * usbBytesPerSample);
                    }
                }
                switch (usbBytesPerSample)
                {
                case 1:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        BYTE * src = &(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                        BYTE * dst = &(asioBuffer[(asioWriteStartIndex + index) * asioSampleSize + asioByteOffset]);
                        *dst = *src;
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        BYTE * src = &(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                        BYTE * dst = &(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                        *dst = *src;
                    }
                    break;
                case 2:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        *(USHORT *)&(asioBuffer[(asioWriteStartIndex + index) * asioSampleSize + asioByteOffset]) = *(USHORT *)&(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        *(USHORT *)&(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]) = *(USHORT *)&(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                    }
                    break;
                case 3:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        BYTE * src = &(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                        BYTE * dst = &(asioBuffer[(asioWriteStartIndex + index) * asioSampleSize + asioByteOffset]);
                        *dst++ = *src++;
                        *dst++ = *src++;
                        *dst++ = *src++;
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        BYTE * src = &(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                        BYTE * dst = &(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]);
                        *dst++ = *src++;
                        *dst++ = *src++;
                        *dst++ = *src++;
                    }
                    break;
                case 4:
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        *(ULONG *)&(asioBuffer[(asioWriteStartIndex + index) * asioSampleSize + asioByteOffset]) = *(ULONG *)&(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        *(ULONG *)&(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]) = *(ULONG *)&(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                    }
                    break;
                default:
                    break; // max 32bit
                }
            }
        }
    }
    break;
    case UACSampleFormat::UAC_SAMPLE_FORMAT_IEEE_FLOAT: {
        ASSERT(usbBytesPerSample == 4);
        ASSERT(asioSampleSize == 4);
        if ((usbBytesPerSample != 4) || (asioSampleSize != 4))
        {
            break;
        }
        for (ULONG asioCh = 0; asioCh < m_recChannels; ++asioCh)
        {
            ULONG usbCh = asioCh;
            if (usbCh >= usbChannels)
            {
                // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "ASIO IN channel %u is not mapped", asioCh);
                continue;
            }
            if ((m_recChannelsMap & (1ULL << asioCh)) != 0)
            {
                ULONG samplesFirst = samples;
                PBYTE asioBuffer = (PBYTE)m_recBuffer + (m_bufferLength * asioSampleSize * asioCh);

                if (asioWriteStartIndex > asioWriteEndIndex)
                {
                    samplesFirst = m_bufferLength - asioWriteStartIndex;
                }
                if (usbBytesPerSample == 4)
                {
                    for (ULONG index = 0; index < samplesFirst; ++index)
                    {
                        *(float *)&(asioBuffer[(asioWriteStartIndex + index) * asioSampleSize + asioByteOffset]) = *(float *)&(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                    }
                    for (ULONG index = samplesFirst; index < samples; ++index)
                    {
                        *(float *)&(asioBuffer[(index - samplesFirst) * asioSampleSize + asioByteOffset]) = *(float *)&(inBuffer[index * bytesPerBlock + usbCh * usbBytesPerSample]);
                    }
                }
            }
        }
    }
    break;
    default:
        break;
    }

    _InterlockedExchange64((volatile LONG64 *)&m_recHeader->RecCurrentPosition, asioPosition + samples);

CopyToAsioFromInputData_Exit:
    // TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "%!FUNC! Exit");

    return status;
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
bool AsioBufferObject::SetRecDeviceStatus(
    DeviceStatuses statuses
)
{
    bool asioNotify = false;
    if (m_recHeader != nullptr)
    {
        InterlockedOr((PLONG)&m_recHeader->DeviceStatus, toInt(statuses));
        asioNotify = true;
    }
    return asioNotify;
}

_Use_decl_annotations_
PAGED_CODE_SEG
bool AsioBufferObject::EvaluatePositionAndNotifyIfNeeded(
    ULONGLONG  currentTimePCUs,
    ULONGLONG  lastAsioNotifyPCUs,
    ULONGLONG  asioNotifyCount,
    LONG       prevAsioMeasuredPeriodUs,
    LONG       outputReadyDelayUs,
    LONG &     curAsioMeasuredPeriodUs,
    const bool hasInputIsochronousInterface,
    const bool hasOutputIsochronousInterface
)
{
    bool     asioNotify = false;
    LONGLONG asioNotifyPosition = m_notifyPosition;

    PAGED_CODE();

    curAsioMeasuredPeriodUs = 0;

    if (hasInputIsochronousInterface && hasOutputIsochronousInterface)
    {
        asioNotify = ((m_writePosition - asioNotifyPosition) >= m_bufferPeriod) && ((m_readPosition - asioNotifyPosition) >= m_bufferPeriod);
    }
    else if (!hasInputIsochronousInterface)
    {
        // output only
        asioNotify = ((m_readPosition - asioNotifyPosition) >= m_bufferPeriod);
    }
    else if (!hasOutputIsochronousInterface)
    {
        // input only
        asioNotify = ((m_writePosition - asioNotifyPosition) >= m_bufferPeriod);
    }

    if (asioNotify)
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, TRACE_ASIO, " - asio notify: write position %llu, read position %llu, notify position %llu, buffer period %u, current time %llu us, last asio notify %llu us, notify count %llu", m_writePosition, m_readPosition, m_notifyPosition, m_bufferPeriod, currentTimePCUs, lastAsioNotifyPCUs, asioNotifyCount);
        asioNotify = true;
        m_notifyPosition += m_bufferPeriod;
        // Notify the position before counting up.
        _InterlockedExchange64((volatile LONG64 *)&m_recHeader->RecBufferPosition, asioNotifyPosition);
        _InterlockedExchange64((volatile LONG64 *)&m_recHeader->NotifySystemTime, currentTimePCUs);
        if (m_userNotificationEvent != nullptr)
        {
            KeSetEvent(m_userNotificationEvent, IO_SOUND_INCREMENT, FALSE);
        }
        if (lastAsioNotifyPCUs && (currentTimePCUs > lastAsioNotifyPCUs))
        {
            curAsioMeasuredPeriodUs = (LONG)min(currentTimePCUs - lastAsioNotifyPCUs, MAXLONG);
        }
        ULONG minimumPeriod = m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleRate / 1000;
        if (minimumPeriod < m_bufferPeriod)
        {
            minimumPeriod = m_bufferPeriod;
        }
        LONG thresholdUs = (LONG)((LONGLONG)(minimumPeriod + (m_audioIsochronousEngine->GetUsbLatency().OutputDriverBuffer)) * 1000000LL / m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleRate);
        if ((m_bufferLength * 1000 >= m_bufferPeriod) && (asioNotifyCount >= 2) && (curAsioMeasuredPeriodUs > thresholdUs))
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_ASIO, "ASIO notification interval %dus, last %dus, threshold %dus, output ready %dus.", curAsioMeasuredPeriodUs, prevAsioMeasuredPeriodUs, thresholdUs, outputReadyDelayUs);

            m_deviceContext->ErrorStatistics->LogErrorOccurrence(ErrorStatus::NotificationInterval, curAsioMeasuredPeriodUs);
        }
    }

    return asioNotify;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::SetReady()
{
    PAGED_CODE();

    m_isReady = true;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::ClearReady()
{
    PAGED_CODE();

    m_isReady = false;
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::ResetPositions()
{
    PAGED_CODE();

    // Start the next ASIO session from the same state as a newly set buffer, so the stream side
    // (IsInitialized) and the user-mode driver count from zero again.
    m_notifyPosition = 0LL;
    m_readPosition = 0LL;
    m_writePosition = 0LL;

    if (m_recHeader != nullptr)
    {
        InterlockedExchange(&m_recHeader->ReadyBuffers, 0);
        InterlockedAnd((PLONG)&m_recHeader->DeviceStatus, ~toInt(DeviceStatuses::OverloadDetected));
        _InterlockedExchange64((volatile LONG64 *)&m_recHeader->PlayBufferPosition, 0LL);
        _InterlockedExchange64((volatile LONG64 *)&m_recHeader->RecCurrentPosition, 0LL);
        // The user-mode driver starts each session expecting the first notification at position 0,
        // one period after its initial value of -period. Use that value here, so a notification
        // left over from the previous session reads as no progress instead of a jump.
        _InterlockedExchange64((volatile LONG64 *)&m_recHeader->RecBufferPosition, -(LONGLONG)m_bufferPeriod);
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::SendNotificationToAsio()
{
    PAGED_CODE();

    if (m_userNotificationEvent != nullptr)
    {
        KeSetEvent(m_userNotificationEvent, IO_SOUND_INCREMENT, false);
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
void AsioBufferObject::UpdateCurrentSampleRate()
{
    PAGED_CODE();

    if (m_recHeader != nullptr)
    {
        m_recHeader->CurrentSampleRate = m_audioIsochronousEngine->GetAudioStreamPropertySet().AudioProperty.SampleRate;
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
PKEVENT AsioBufferObject::GetOutputReadyEvent() const noexcept
{
    PAGED_CODE();

    return m_outputReadyEvent;
}
