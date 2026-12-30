#pragma once

#ifndef HELLTECH_SYS_THREAD_H
#define HELLTECH_SYS_THREAD_H

#include <ht_core_types.h>

struct sys_thread
{
    u64	hndl;
    u32	threadId;
};

#ifndef HT_THREAD_CALLING_CONV
#define HT_THREAD_CALLING_CONV
#endif

using PfnSysThreadProc = u32( HT_THREAD_CALLING_CONV * )( void* );

sys_thread  SysCreateThread( u64 stackSize, PfnSysThreadProc ThreadProc, void* pData, const wchar_t* name );
void        SysThreadSleep( u32 milliSecs );
void        SysNameThread( u64 hThread, const wchar_t* name );

#endif //!HELLTECH_SYS_THREAD_H