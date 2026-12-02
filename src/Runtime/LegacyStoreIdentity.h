// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <appmodel.h>
#include <cstring>
#include <mutex>
#include <algorithm>

// The installer supplies a catalog lookup hint for a verified APPX installation.
// It is not ownership evidence. The existing receipt transport still verifies
// the selected Store account, signed receipt, product, SKU and expiry.
// Keep this separate from GDK initialization and its MicrosoftGame.config.
inline const char *legacy_store_product_id()
{
    static std::once_flag once;
    static char product[13] = {};
    std::call_once(once, [] {
        char id[13];
        WCHAR expected[257], actual[257];
        UINT32 length = ARRAY_SIZE(actual);
        if (GetEnvironmentVariableA("NEXUS_UWP_STORE_PRODUCT_ID", id, sizeof(id)) != 12 ||
            !std::all_of(id, id + 12, [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'); })) return;
        const auto count = GetEnvironmentVariableW(L"WINE_APPX_LAUNCH_PACKAGE", expected, ARRAY_SIZE(expected));
        if (!count || count >= ARRAY_SIZE(expected) ||
            GetCurrentPackageFullName(&length, actual) != ERROR_SUCCESS ||
            wcscmp(expected, actual)) return;
        memcpy(product, id, sizeof(product));
    });
    return *product ? product : nullptr;
}
