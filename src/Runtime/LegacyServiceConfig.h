// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <windows.h>
#include <winstring.h>
#include "windows.data.json.h"
#include <charconv>
#include <cmath>
#include <string_view>

namespace nexus
{
inline std::string_view LegacyServiceConfigJson( std::string_view bytes )
{
    if ( bytes.starts_with("\xef\xbb\xbf") ) bytes.remove_prefix(3);
    return bytes;
}

inline HRESULT ParseLegacyTitleId( ABI::Windows::Data::Json::IJsonValue *title, UINT32 &parsedTitle )
{
    double number;
    HRESULT hr = title->GetNumber( &number );
    if ( SUCCEEDED(hr) )
    {
        if ( !std::isfinite(number) || number <= 0 || number > MAXDWORD || std::floor(number) != number )
            return E_INVALIDARG;
        parsedTitle = static_cast<UINT32>(number);
        return S_OK;
    }

    HSTRING titleText;
    if ( FAILED(hr = title->GetString(&titleText)) ) return hr;
    UINT32 length;
    const WCHAR *raw = WindowsGetStringRawBuffer( titleText, &length );
    char ascii[10];
    hr = E_INVALIDARG;
    if ( length && length <= sizeof(ascii) )
    {
        UINT32 i;
        for ( i = 0; i < length && raw[i] <= 127; ++i ) ascii[i] = static_cast<char>(raw[i]);
        if ( i == length )
        {
            std::string_view input( ascii, length );
            int base = 10;
            if ( input.starts_with("0x") || input.starts_with("0X") )
            {
                input.remove_prefix(2);
                base = 16;
            }
            const char *end = input.data() + input.size();
            auto result = std::from_chars( input.data(), end, parsedTitle, base );
            if ( base == 10 && (result.ec != std::errc{} || result.ptr != end) )
                result = std::from_chars( input.data(), end, parsedTitle, 16 );
            if ( result.ec == std::errc{} && result.ptr == end && parsedTitle ) hr = S_OK;
        }
    }
    WindowsDeleteString( titleText );
    return hr;
}
}
