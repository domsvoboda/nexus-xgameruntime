/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Separate opt-in from the identifier-free DLC stream. Only the canonical
 * catalog ID copied into the async context may reach stderr. */
#pragma once
#include <windows.h>
#include <stdio.h>

enum class license_api { preview, package_preview, durable, package };
enum class license_source { live, prefetch, none };
inline unsigned license_trace_count = 0; // Protected by license_trace_lock.
inline SRWLOCK license_trace_lock = SRWLOCK_INIT;

inline void license_trace( license_api api, const char ( &product )[13], license_source source, HRESULT hr )
{
    const DWORD saved = GetLastError();
    char flag[2]{};
    if ( GetEnvironmentVariableA( "NEXUS_STORE_LICENSE_DIAGNOSTICS", flag, sizeof( flag ) ) == 1 &&
         flag[0] == '1' && TryAcquireSRWLockExclusive( &license_trace_lock ) )
    {
        const char *name = api == license_api::preview ? "preview" :
                           api == license_api::package_preview ? "package_preview" :
                           api == license_api::durable ? "durable" : api == license_api::package ? "package" : nullptr;
        const char *origin = source == license_source::live ? "live" : source == license_source::prefetch ? "prefetch" :
                             source == license_source::none ? "none" : nullptr;
        bool valid = product[12] == 0;
        for ( unsigned i = 0; valid && i < 12; ++i )
            valid = ( product[i] >= 'A' && product[i] <= 'Z' ) || ( product[i] >= '0' && product[i] <= '9' );
        if ( valid && name && origin && license_trace_count < 256 )
        {
            char line[96];
            int n = snprintf( line, sizeof( line ), "NEXUS_STORE_LICENSE_V1 %s %.12s %s %08lX\n", name, product,
                              origin, ( unsigned long )( UINT32 )hr );
            HANDLE err = GetStdHandle( STD_ERROR_HANDLE );
            DWORD written;
            if ( n > 0 && ( size_t )n < sizeof( line ) && err && err != INVALID_HANDLE_VALUE )
            {
                ++license_trace_count;
                WriteFile( err, line, ( DWORD )n, &written, NULL );
            }
        }
        ReleaseSRWLockExclusive( &license_trace_lock );
    }
    SetLastError( saved );
}
