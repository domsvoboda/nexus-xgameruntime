/* SPDX-License-Identifier: MIT
 * Compile and exercise the private ABI from C through the candidate DLL. */
#include <windows.h>
#include <nexus/auth-session.h>
#include <nexus/legacy-gamesave.h>
#include <stdio.h>
static unsigned checks, failures;
#define CHECK(value) do { ++checks; if (!(value)) { ++failures; printf("FAIL line=%u\n", __LINE__); } } while (0)
int main(void)
{
    HMODULE module = LoadLibraryA("xgameruntime.dll");
    CHECK(module != NULL);
    if (!module) return 1;
    typedef int32_t (NEXUS_AUTH_CALL *GetApi)(uint32_t, NexusAuthApiV1 *);
    GetApi get = (GetApi)GetProcAddress(module, "NexusAuthGetApi");
    CHECK(get != NULL);
    if (!get) return 1;
    NexusAuthApiV1 api = {0}; api.size = sizeof(api);
    CHECK(get(2, &api) == E_INVALIDARG);
    CHECK(get(1, &api) == S_OK);
    CHECK(api.size == sizeof(api) && api.version == 1);
    CHECK(api.open && api.request && api.cancel && api.invalidate && api.close && api.free_result);
    NexusAuthContextV1 context = { sizeof(context), 1, "https://xsts.auth.xboxlive.com", "fixture",
        "Fixture.Package_123", "fixture-client", 1, 4660, 0 };
    NexusAuthSession *session = NULL;
    CHECK(api.open(&context, &session) == S_OK);
    CHECK(session != NULL);
    NexusAuthRequestV1 request = {0}; request.size = sizeof(request); request.version = 1;
    request.account_generation = 1; request.correlation_id = 987;
    request.method = "GET"; request.url = "https://service.example.invalid/api";
    NexusAuthResultV1 *result = NULL;
    request.body_size = 1; /* Invalid pointer/length: no backend or cloud access. */
    CHECK(api.request(session, &request, &result) == E_INVALIDARG);
    CHECK(result == NULL);
    api.free_result(result); api.close(session);
    typedef int32_t (NEXUS_AUTH_CALL *Resolve)(const NexusAuthContextV1 *, uint64_t, NexusAuthBindingV1 *);
    Resolve resolve = (Resolve)GetProcAddress(module, "NexusAuthResolveAccount");
    CHECK(resolve != NULL);
    if (resolve) {
        NexusAuthBindingV1 binding = {0}; binding.size = sizeof(binding); binding.version = 1;
        context.account_handle = ""; context.account_generation = 0; context.title_id = 0;
        CHECK(resolve(&context, 987, &binding) == E_INVALIDARG);
        CHECK(binding.account_generation == 0 && binding.account_handle[0] == 0);
    }
    typedef int32_t (NEXUS_AUTH_CALL *ResolveClient)(const NexusAuthContextV1 *, uint64_t, NexusAuthClientV1 *);
    ResolveClient resolve_client = (ResolveClient)GetProcAddress(module, "NexusAuthResolveClient");
    CHECK(resolve_client != NULL);
    if (resolve_client) {
        NexusAuthClientV1 client = {0}; client.size = sizeof(client); client.version = 1;
        context.client_id = ""; context.title_id = 0;
        CHECK(resolve_client(&context, 987, &client) == E_INVALIDARG);
        CHECK(client.client_id[0] == 0);
    }
    typedef int32_t (NEXUS_AUTH_CALL *GetClaims)(uint32_t, const NexusAuthResultV1 *, NexusAuthResultClaimsV1 *);
    GetClaims get_claims = (GetClaims)GetProcAddress(module, "NexusAuthGetResultClaims");
    CHECK(get_claims != NULL);
    if (get_claims) {
        NexusAuthResultClaimsV1 claims = {sizeof(claims), 1, NULL};
        NexusAuthResultV1 cancelled = {sizeof(cancelled), 1, NexusAuthCancelled};
        CHECK(get_claims(1, NULL, NULL) == E_POINTER);
        CHECK(get_claims(2, NULL, &claims) == E_INVALIDARG);
        CHECK(get_claims(1, NULL, &claims) == E_INVALIDARG && !claims.privileges);
        CHECK(get_claims(1, &cancelled, &claims) == E_ACCESSDENIED && !claims.privileges);
    }
    typedef int32_t (NEXUS_SAVE_CALL *GetSaveApi)(uint32_t, NexusLegacyGameSaveApiV1 *);
    GetSaveApi get_save = (GetSaveApi)GetProcAddress(module, "NexusGetLegacyGameSaveApi");
    CHECK(get_save != NULL);
    if (get_save) {
        NexusLegacyGameSaveApiV1 save = {0};
        save.size = sizeof(save);
        save.version = 1;
        CHECK(get_save(2, &save) == E_INVALIDARG);
        CHECK(get_save(1, &save) == S_OK);
        CHECK(save.size == sizeof(save) && save.version == 1);
        CHECK(save.open && save.close && save.quota && save.containers && save.delete_container &&
              save.container && save.close_container && save.blobs && save.read && save.update &&
              save.write && save.remove && save.submit && save.close_update && save.free_buffer &&
              save.changed && save.read_many);
        if (save.open) {
            void *provider = NULL;
            CHECK(save.open("invalid-scid", &provider) == E_INVALIDARG && !provider);
        }
    }
    CHECK(FreeLibrary(module));
    printf("CHECKS %u FAILURES %u\n", checks, failures);
    return failures ? 1 : 0;
}
