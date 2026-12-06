/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Private versioned ABI between Wine's legacy WinRT projection and Nexus.
 * All returned buffers belong to the runtime until free_buffer is called.
 * Callback strings are borrowed only for the duration of the callback. */
#ifndef NEXUS_LEGACY_GAMESAVE_H
#define NEXUS_LEGACY_GAMESAVE_H
#include <stdint.h>
#define NEXUS_SAVE_CALL __cdecl
#pragma pack(push,8)
typedef uint32_t (NEXUS_SAVE_CALL *NexusSaveContainerVisitor)(const char *,const char *,uint64_t,int64_t,uint32_t,void *);
typedef uint32_t (NEXUS_SAVE_CALL *NexusSaveDataVisitor)(const char *,const void *,uint32_t,void *);
typedef uint32_t (NEXUS_SAVE_CALL *NexusSaveStringVisitor)(const char *,void *);
typedef uint32_t (NEXUS_SAVE_CALL *NexusSaveBlobVisitor)(const char *,uint32_t,void *);
typedef struct NexusLegacyGameSaveApiV1
{
    uint32_t size,version;
    /* Derives the real package/title/SCID from the calling process. Requires
     * an explicit backend user-only policy and a live selected-account lease. */
    int32_t (NEXUS_SAVE_CALL *open)(const char *,void **);
    void (NEXUS_SAVE_CALL *close)(void *);
    int32_t (NEXUS_SAVE_CALL *quota)(void *,int64_t *);
    int32_t (NEXUS_SAVE_CALL *containers)(void *,const char *,NexusSaveContainerVisitor,void *);
    int32_t (NEXUS_SAVE_CALL *delete_container)(void *,const char *);
    int32_t (NEXUS_SAVE_CALL *container)(void *,const char *,void **);
    void (NEXUS_SAVE_CALL *close_container)(void *);
    int32_t (NEXUS_SAVE_CALL *blobs)(void *,const char *,NexusSaveBlobVisitor,void *);
    int32_t (NEXUS_SAVE_CALL *read)(void *,const char *,void **,uint32_t *);
    int32_t (NEXUS_SAVE_CALL *update)(void *,const char *,void **);
    int32_t (NEXUS_SAVE_CALL *write)(void *,const char *,const void *,uint32_t);
    int32_t (NEXUS_SAVE_CALL *remove)(void *,const char *);
    int32_t (NEXUS_SAVE_CALL *submit)(void *);
    void (NEXUS_SAVE_CALL *close_update)(void *);
    void (NEXUS_SAVE_CALL *free_buffer)(void *);
    int32_t (NEXUS_SAVE_CALL *changed)(void *,NexusSaveStringVisitor,void *);
    int32_t (NEXUS_SAVE_CALL *read_many)(void *,const char *const *,uint32_t,NexusSaveDataVisitor,void *);
} NexusLegacyGameSaveApiV1;
#pragma pack(pop)
#ifdef __cplusplus
extern "C" {
#endif
int32_t NEXUS_SAVE_CALL NexusGetLegacyGameSaveApi(uint32_t,NexusLegacyGameSaveApiV1 *);
#ifdef __cplusplus
}
#endif
#endif
