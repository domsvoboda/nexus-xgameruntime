// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <windows.h>

namespace nexus
{
/* Wine duplicates this manual-reset event and waits only at successful process
 * exit, before terminating workers, with its own deadline. Never join a worker
 * on a title thread or from DllMain. One registration covers all providers. */
struct PendingUploads
{
    using Register = LONG ( WINAPI * )( HANDLE );
    SRWLOCK lock = SRWLOCK_INIT;
    HANDLE done = nullptr;
    unsigned count = 0;
    bool reserved = false;
    Register installed = nullptr;

    bool begin( Register install ) noexcept
    {
        if ( !install ) return false;
        AcquireSRWLockExclusive( &lock );
        if ( !count && !reserved )
        {
            done = CreateEventW( nullptr, TRUE, FALSE, nullptr );
            if ( done && install( done ) < 0 )
            {
                CloseHandle( done );
                done = nullptr;
            }
            if ( done ) installed = install;
        }
        bool armed = done != nullptr;
        if ( armed ) ++count;
        ReleaseSRWLockExclusive( &lock );
        return armed;
    }

    void finish() noexcept
    {
        AcquireSRWLockExclusive( &lock );
        if ( !--count )
        {
            SetEvent( done );
            if ( !reserved ) installed( nullptr );
            CloseHandle( done );
            done = nullptr;
            installed = nullptr;
        }
        ReleaseSRWLockExclusive( &lock );
    }

    /* Wine has a single slot. The existing PlayFab bridge registers its drain
     * before arming cleanup. Never replace or clear its shutdown event. */
    void reserveForBridge() noexcept
    {
        AcquireSRWLockExclusive( &lock );
        reserved = true;
        ReleaseSRWLockExclusive( &lock );
    }
};
inline PendingUploads pendingUploads;
}
