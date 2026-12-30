#pragma once

#ifndef WIN32_ERR_H
#define WIN32_ERR_H

#include "DEFS_WIN32_NO_BS.h"
#include <Windows.h>

#include <ht_error.h>

inline bool Win32IsHandleValid( HANDLE h ) { return INVALID_HANDLE_VALUE != h; }

inline void Win32WriteLastErr( LPTSTR lpsLineFile )
{
    constexpr DWORD FORMAT_MSG_FLAGS = FORMAT_MESSAGE_FROM_SYSTEM
        | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK;

    char	msg[ 2048 ] = {};
    DWORD	dwErr		= GetLastError();

    char*   pErrStr = std::format_to_n( msg, std::size( msg ) - 1, "{}", lpsLineFile ).out;
    DWORD	bytesFormatted = FormatMessageA( FORMAT_MSG_FLAGS, nullptr, dwErr, 0,
        pErrStr, DWORD( std::end( msg ) - pErrStr ), nullptr );

    if( 0 == bytesFormatted )
    {
        std::memset( msg, 0, std::size( msg ) );
        std::format_to_n( msg, std::size( msg ) - 1,
            "{} {} formated 0 bytes, exited with: {}", lpsLineFile, __func__, GetLastError() );
    }

    return SysErrMsgBox( msg );
}

#define WIN_CHECK( winExpr )												\
do{																			\
    constexpr char WIN_ERR_STR[] = RUNTIME_ERR_LINE_FILE_STR"\nWIN_ERR: ";	\
    if( !bool( winExpr ) ) [[ unlikely ]]                                   \
    {																		\
        Win32WriteLastErr( ( LPSTR ) WIN_ERR_STR );							\
        std::abort();														\
    }																		\
}while( 0 )

#endif // !WIN32_ERR_H
