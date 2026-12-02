// SPDX-License-Identifier: LGPL-2.1-or-later
#include <windows.h>
#include <winstring.h>
#include "../System/Ui/Popups.h"
HRESULT nexus_store_get_all_activation_factories(HSTRING name, void **out);
extern "C" HRESULT WINAPI DllGetActivationFactory(HSTRING name, void **out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    HRESULT hr = nexus_store_get_all_activation_factories(name, out);
    if (hr != CLASS_E_CLASSNOTAVAILABLE) return hr;
    return nexus_popup_get_activation_factory(name, out);
}
extern "C" HRESULT WINAPI DllCanUnloadNow() { return S_FALSE; }
