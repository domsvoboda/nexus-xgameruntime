/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Versioned Nexus ABI for Wine's legacy Xbox authentication provider. */
#ifndef NEXUS_AUTH_SESSION_H
#define NEXUS_AUTH_SESSION_H
#include <stdint.h>
#ifdef _WIN32
#define NEXUS_AUTH_CALL __cdecl
#else
#define NEXUS_AUTH_CALL
#endif
#ifdef __cplusplus
extern "C" {
#endif
#pragma pack(push, 8)
#define NEXUS_AUTH_VERSION 1u
typedef struct NexusAuthSession NexusAuthSession;
typedef enum NexusAuthOutcome {
    NexusAuthNone = 0, NexusAuthSuccess = 1, NexusAuthUnsupported = 2,
    NexusAuthBackendRequired = 3, NexusAuthAccountChanged = 4,
    NexusAuthInteractionRequired = 5, NexusAuthCancelled = 6,
    NexusAuthClaimsUnavailable = 7, NexusAuthExpired = 8, NexusAuthProviderError = 9
} NexusAuthOutcome;
typedef enum NexusAuthIntent {
    NexusAuthSilent = 0, NexusAuthInteractive = 1, NexusAuthSwitch = 2
} NexusAuthIntent;
typedef struct NexusAuthContextV1 {
    uint32_t size, version;
    const char *provider, *account_handle, *package_family, *client_id;
    uint64_t account_generation;
    uint32_t title_id, reserved;
} NexusAuthContextV1;
typedef struct NexusAuthRequestV1 {
    uint32_t size, version;
    uint64_t correlation_id, account_generation;
    NexusAuthIntent intent;
    uint32_t force_refresh;
    /* Supplied legacy values are carried without inventing defaults. V1 does
     * not implement the measured legacy policy and rejects nonempty values. */
    const char *scope, *client_id, *target, *policy;
    const char *method, *url, *headers;
    const void *body;
    uint32_t body_size, reserved;
} NexusAuthRequestV1;
#define NEXUS_AUTH_PROFILE_SISU 1u
#define NEXUS_AUTH_PROFILE_BROKER 2u
#define NEXUS_AUTH_PROFILE_XSTS 4u
/* account_id is a backend MSA-derived pseudonym, not Microsoft WebAccount.Id.
 * Environment/Sandbox remain empty when authenticated claims are unavailable. */
#define NEXUS_AUTH_PROFILE_MSA_BINDING 8u
/* Explicit account-only credential route; no title token is requested. */
#define NEXUS_AUTH_PROFILE_USER_ONLY 16u
#define NEXUS_AUTH_PROFILE_ACCEPTED_DEPLOYMENT 32u
#define NEXUS_AUTH_PROFILE_PROVIDER_ID 64u
/* The matched NSAL endpoint explicitly has no SignaturePolicyIndex. */
#define NEXUS_AUTH_PROFILE_UNSIGNED_ENDPOINT 128u
typedef struct NexusAuthResultV1 {
    uint32_t size, version;
    NexusAuthOutcome outcome;
    int32_t detail;
    uint64_t correlation_id, account_generation, expires_filetime, cache_generation;
    uint32_t profile_provenance, http_status;
    char xbox_user_id[21], gamertag[101], age_group[16];
    char environment[16], sandbox[64], account_id[128];
    /* Issued Xbox Authorization header value. Native legacy WAM output has
     * the same observed shape, but equivalence to this result is unverified.
     * Strings live until free_result; never free using another CRT. */
    const char *token, *signature;
} NexusAuthResultV1;
/* Optional result extension. Borrowed strings have the same lifetime as result.
 * NULL privileges means the authenticated issuer did not provide that claim. */
typedef struct NexusAuthResultClaimsV1 {
    uint32_t size, version;
    const char *privileges;
} NexusAuthResultClaimsV1;
int32_t NEXUS_AUTH_CALL NexusAuthGetResultClaims(uint32_t version, const NexusAuthResultV1 *result,
    NexusAuthResultClaimsV1 *claims);
typedef struct NexusAuthApiV1 {
    uint32_t size, version;
    int32_t (NEXUS_AUTH_CALL *open)(const NexusAuthContextV1 *, NexusAuthSession **);
    int32_t (NEXUS_AUTH_CALL *request)(NexusAuthSession *, const NexusAuthRequestV1 *, NexusAuthResultV1 **);
    void (NEXUS_AUTH_CALL *cancel)(NexusAuthSession *);
    void (NEXUS_AUTH_CALL *invalidate)(NexusAuthSession *);
    void (NEXUS_AUTH_CALL *close)(NexusAuthSession *);
    void (NEXUS_AUTH_CALL *free_result)(NexusAuthResultV1 *);
} NexusAuthApiV1;
typedef struct NexusAuthBindingV1 {
    uint32_t size, version;
    uint64_t account_generation, expires_filetime;
    char account_handle[65], account_id[128];
} NexusAuthBindingV1;
/* Resolves only a unique client explicitly authorized by the backend host for
 * the supplied package/title. This is not proof of a Store entitlement. */
typedef struct NexusAuthClientV1 {
    uint32_t size, version;
    char client_id[257];
} NexusAuthClientV1;
/* context has an empty account_handle and zero account_generation. Copy the
 * returned handle/generation into the context before open. No UI or selection. */
int32_t NEXUS_AUTH_CALL NexusAuthResolveAccount(const NexusAuthContextV1 *context,
    uint64_t correlation_id, NexusAuthBindingV1 *binding);
int32_t NEXUS_AUTH_CALL NexusAuthResolveClient(const NexusAuthContextV1 *context,
    uint64_t correlation_id, NexusAuthClientV1 *client);
int32_t NEXUS_AUTH_CALL NexusAuthGetApi(uint32_t version, NexusAuthApiV1 *api);
int32_t NEXUS_AUTH_CALL NexusAuthValidateAccount(const NexusAuthContextV1 *context, uint64_t correlation_id);
/* Separate opt-in route. Empty client id, host-authorized user-only policy,
 * default NSAL endpoints and a genuine proof-bound account XSTS; never title auth. */
int32_t NEXUS_AUTH_CALL NexusAuthValidateUserOnlyAccount(const NexusAuthContextV1 *context, uint64_t correlation_id);
int32_t NEXUS_AUTH_CALL NexusAuthGetUserOnlyApi(uint32_t version, NexusAuthApiV1 *api);
int32_t NEXUS_AUTH_CALL NexusAuthResolveUserOnlyAccount(const NexusAuthContextV1 *context,
    uint64_t correlation_id, NexusAuthBindingV1 *binding);
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
