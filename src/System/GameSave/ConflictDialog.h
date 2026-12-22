/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "cloud-choice.h"

static SaveConflictChoice show_save_conflict( const NexusCloudInfo &details )
{
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive( &lock );
    int selected = nexus_cloud_choice( &details );
    ReleaseSRWLockExclusive( &lock );
    return selected == NC_LOCAL ? SaveConflictChoice::Local :
           selected == NC_CLOUD ? SaveConflictChoice::Cloud : SaveConflictChoice::Cancel;
}
