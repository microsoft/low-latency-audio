// Copyright (c) Yamaha Corporation.
// Licensed under the MIT License
// ============================================================================
// This is part of the Microsoft Low-Latency Audio driver project.
// Further information: https://aka.ms/asio
// ============================================================================

/*++

Module Name:

    ErrorStatistics.h

Abstract:

    Implement a class for error statistics.

Environment:

    Kernel-mode Driver Framework

--*/

#include "Driver.h"
#include "Device.h"
#include "Public.h"
#include "Common.h"
#include "ErrorStatistics.h"

#ifndef __INTELLISENSE__
#include "ErrorStatistics.tmh"
#endif

_Use_decl_annotations_
PAGED_CODE_SEG
ErrorStatistics *
ErrorStatistics::Create()
{
    PAGED_CODE();

    return new (POOL_FLAG_NON_PAGED, DRIVER_TAG) ErrorStatistics();
}

_Use_decl_annotations_
PAGED_CODE_SEG
ErrorStatistics::ErrorStatistics()
{
    PAGED_CODE();
}

_Use_decl_annotations_
PAGED_CODE_SEG
ErrorStatistics::~ErrorStatistics()
{
    PAGED_CODE();
}

_Use_decl_annotations_
NONPAGED_CODE_SEG
void ErrorStatistics::LogErrorOccurrence(ErrorStatus errorStatus, ULONG option)
{
    const ULONG index = static_cast<ULONG>(errorStatus);
    if ((index == 0) || (index >= ARRAYSIZE(m_driverError)))
    {
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_DEVICE, "Unknown error statistic %u", index);
        return;
    }
    InterlockedIncrement((PLONG)&m_driverError[index]);
    InterlockedExchange((PLONG)&m_driverErrorOption[index], option);
    if ((errorStatus == ErrorStatus::VendorControlFailed) || (errorStatus == ErrorStatus::UrbFailed) ||
        (errorStatus == ErrorStatus::AudioPacketLoss) || (errorStatus == ErrorStatus::BufferOverrun))
    {
        InterlockedIncrement((PLONG)&m_totalDriverError);
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
void ErrorStatistics::SetBandWidthError()
{
    PAGED_CODE();

    m_deviceStatus |= toInt(DeviceInternalStatuses::BandWidthError);
}

_Use_decl_annotations_
PAGED_CODE_SEG
void ErrorStatistics::ClearBandWidthError()
{
    PAGED_CODE();

    m_deviceStatus &= ~toInt(DeviceInternalStatuses::BandWidthError);
}

_Use_decl_annotations_
PAGED_CODE_SEG
void ErrorStatistics::Report()
{
    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, " ErrorStatistics since device start: status 0x%x, driver errors 0x%x, bus errors 0x%x", m_deviceStatus, m_totalDriverError, m_totalBusError);

    for (ULONG index = 1; index < ARRAYSIZE(m_driverError); index++)
    {
        if ((m_driverError[index] != 0) ||
            (m_driverErrorOption[index] != 0) ||
            (m_busError[index] != 0))
        {
            TraceEvents(TRACE_LEVEL_WARNING, TRACE_DEVICE, " - [%d], 0x%x, 0x%x, 0x%x, %s", index, m_driverError[index], m_driverErrorOption[index], m_busError[index], GetStatusString(index));
        }
    }
}

_Use_decl_annotations_
PAGED_CODE_SEG
const char * ErrorStatistics::GetStatusString(int index) const
{
    char * string = "";
    PAGED_CODE();

    switch ((ErrorStatus)index)
    {
    case ErrorStatus::BusTimeEstimate:
        string = "USB frame estimate (frames)";
        break;
    case ErrorStatus::VendorControlFailed:
        string = "vendor control failed";
        break;
    case ErrorStatus::MixerWait:
        string = "mixer wait for completion (us)";
        break;
    case ErrorStatus::OutputReadyDelay:
        string = "time to observe ASIO output ready (us)";
        break;
    case ErrorStatus::LowOutputLead:
        string = "low output lead observations (last deficit in USB frames)";
        break;
    case ErrorStatus::NotificationInterval:
        string = "long ASIO notification interval (us)";
        break;
    case ErrorStatus::CompletionGap:
        string = "long USB completion interval (us)";
        break;
    case ErrorStatus::UrbFailed:
        string = "urb failed";
        break;
    case ErrorStatus::AudioPacketLoss:
        string = "transfer with failed or replaced audio packets";
        break;
    case ErrorStatus::BufferOverrun:
        string = "USB ring underrun or overrun";
        break;
    default:
        break;
    }
    return string;
}
