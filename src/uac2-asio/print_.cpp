// Copyright (c) Yamaha Corporation.
// Licensed under the MIT License
// ============================================================================
// This is part of the Microsoft Low-Latency Audio driver project.
// Further information: https://aka.ms/asio
// ============================================================================

/*++

Module Name:

    print_.cpp

Abstract:

    TBD

Environment:

    TBD

--*/

#include "framework.h"
#include "print_.h"

#if defined(_MANAGED)
#pragma unmanaged
#endif //_MANAGED

extern "C" void message_print_(const TCHAR * pTextForPrint, ...)
{
    va_list args;
    va_start(args, pTextForPrint);

#if defined(_CONSOLE)
    _vtprintf_s(pTextForPrint, args);
#else
    TCHAR message[MAX_DEBUG_MESSAGE_LENGTH];

    // _TRUNCATE: overly long messages are truncated instead of invoking the invalid parameter handler.
    _vsntprintf_s(message, MAX_DEBUG_MESSAGE_LENGTH, _TRUNCATE, pTextForPrint, args);
    OutputDebugString(message);
#endif

    va_end(args);
}

extern "C" void get_formatted_error_message_(TCHAR * buffer, ULONG length)
{
    const DWORD lastError = GetLastError();
    TCHAR *     message = nullptr;

    if ((buffer == nullptr) || (length == 0))
    {
        return;
    }
    buffer[0] = _T('\0');

    const DWORD characterCount = FormatMessage(
        FORMAT_MESSAGE_ALLOCATE_BUFFER |
            FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        lastError,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPTSTR)&message,
        0,
        nullptr
    );

    if ((characterCount == 0) || (message == nullptr))
    {
        error_print_(_T("FormatMessage failed for error %u.\n"), lastError);
        return;
    }

    error_print_(_T("obtained error message: %s\n"), message);
    _tcsncpy_s(buffer, length, message, _TRUNCATE);

    LocalFree(message);
}
