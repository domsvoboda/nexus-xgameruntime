// SPDX-License-Identifier: MIT
#include "../../src/private.h"
#include "../../src/HttpClient.h"
#include <winhttp.h>
#include <wincrypt.h>
#include <cstdio>
#include <cstring>
#include "../../src/HttpClient.cpp"

static BOOL trust_ca(const char *filename)
{
    char prefix[2048];
    DWORD size = GetEnvironmentVariableA("WINEPREFIX", prefix, sizeof(prefix));
    char expected[2048];
    DWORD expected_size = GetEnvironmentVariableA("NEXUS_HTTP_REUSE_TEST_PREFIX", expected, sizeof(expected));
    if (!size || size >= sizeof(prefix) || !expected_size || expected_size >= sizeof(expected) ||
        strcmp(prefix, expected) || !strstr(prefix, "/http-reuse-fixture-")) return FALSE;
    FILE *file = fopen(filename, "rb");
    if (!file) return FALSE;
    BYTE data[16384];
    size_t length = fread(data, 1, sizeof(data), file);
    BOOL whole = feof(file);
    fclose(file);
    if (!whole || !length) return FALSE;
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_A, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, "ROOT");
    if (!store) return FALSE;
    BOOL result = CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, data, length, CERT_STORE_ADD_REPLACE_EXISTING, NULL);
    CertCloseStore(store, 0);
    return result;
}

int main(int argc, char **argv)
{
    if (argc != 3 || !trust_ca(argv[2])) return 2;
    for (unsigned i = 0; i < 8; ++i)
    {
        WCHAR url[256];
        swprintf(url, 256, L"https://localhost:%u/round/%u", unsigned(atoi(argv[1])), i);
        DWORD status = 0;
        BYTE *body = nullptr;
        SIZE_T size = 0;
        const WCHAR *method = i % 4 == 3 ? L"DELETE" : L"PUT";
        const DWORD payload_size = i % 4 == 1 ? 26 : i % 4 == 2 ? 2901 : 0;
        char payload[2901];
        memset(payload, 'a' + i, payload_size);
        HRESULT hr = http_request_raw(method, url, nullptr, payload_size ? payload : nullptr,
                                     payload_size, &status, &body, &size);
        char expected[32];
        int length = snprintf(expected, sizeof(expected), "response-%u", i);
        if (i % 4 == 3) length = 0;
        bool valid = SUCCEEDED(hr) && status == 200 && size == SIZE_T(length) &&
                     (!size || (body && !memcmp(body, expected, size)));
        free(body);
        if (!valid) { printf("FAIL round=%u hr=%08lx status=%lu size=%zu\n", i, hr, status, size); return 1; }
    }
    puts("CHECKS 8 FAILURES 0");
    return 0;
}
