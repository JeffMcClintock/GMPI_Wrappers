#pragma once
/*
#include "../shared/unicode_conversion.h"

using namespace JmUnicodeConversions;
*/

#include <string>
#include <assert.h>
#include <stdint.h>
#if defined(_WIN32)
#undef  WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#undef  NOMINMAX
#define NOMINMAX
#include "windows.h"
#endif

#include "./simdutf/simdutf.h"

/*
For fastest conversion, set USE_SIMD_UTF_CONVERSION to 1 and include simdutf.cpp in the build.
*/
namespace wrapper
{
namespace JmUnicodeConversions
{

inline std::string WStringToUtf8(const std::wstring& p_cstring )
{
    std::string res;

#ifdef USE_SIMD_UTF_CONVERSION
    if constexpr(sizeof(wchar_t) == 2)
    {
        assert(sizeof(wchar_t) == 2);

        const size_t expected_utf8words = simdutf::utf8_length_from_utf16le((const char16_t*) p_cstring.data(), p_cstring.size());

        res.resize(expected_utf8words);

        [[maybe_unused]] const auto r = simdutf::convert_utf16le_to_utf8((const char16_t*) p_cstring.data(), p_cstring.size(), (char*) res.data());
    }
    else
    {
        assert(sizeof(wchar_t) == 4);

        const size_t expected_utf8words = simdutf::utf8_length_from_utf32((const char32_t*) p_cstring.data(), p_cstring.size());

        res.resize(expected_utf8words);

        [[maybe_unused]] const auto r = simdutf::convert_utf32_to_utf8((const char32_t*) p_cstring.data(), p_cstring.size(), (char*) res.data());
    }
#else
#if defined(_WIN32)
    const size_t size = WideCharToMultiByte(
		CP_UTF8,
		0,
		p_cstring.data(),
		static_cast<int>(p_cstring.size()),
		0,
		0,
		NULL,
		NULL
	);
    
	res.resize(size);

	WideCharToMultiByte(
		CP_UTF8,
		0,
		p_cstring.data(),
		static_cast<int>(p_cstring.size()),
		const_cast<LPSTR>(res.data()),
		static_cast<int>(size),
		NULL,
		NULL
	);
#else
	// By hand, not wcstombs(): that follows the host's locale, and fails on any non-ASCII
	// character where the locale is not UTF-8. wchar_t is a whole code point here.
	for (const wchar_t wc : p_cstring)
	{
		auto c = static_cast<uint32_t>(wc);
		if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
			c = 0xFFFD; // not a character: the replacement character

		if (c < 0x80)
		{
			res += static_cast<char>(c);
		}
		else if (c < 0x800)
		{
			res += static_cast<char>(0xC0 | (c >> 6));
			res += static_cast<char>(0x80 | (c & 0x3F));
		}
		else if (c < 0x10000)
		{
			res += static_cast<char>(0xE0 | (c >> 12));
			res += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
			res += static_cast<char>(0x80 | (c & 0x3F));
		}
		else
		{
			res += static_cast<char>(0xF0 | (c >> 18));
			res += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
			res += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
			res += static_cast<char>(0x80 | (c & 0x3F));
		}
	}
#endif
#endif
	return res;
}

inline std::wstring Utf8ToWstring(const char* pstr, size_t psize)
{
	std::wstring res;

#ifdef USE_SIMD_UTF_CONVERSION
    if constexpr(sizeof(wchar_t) == 2)
    {
        const size_t expected_utf16words = simdutf::utf16_length_from_utf8(pstr, psize);

        res.resize(expected_utf16words);

        [[maybe_unused]] const auto r = simdutf::convert_utf8_to_utf16le(pstr, psize, (char16_t*) res.data());
    }
    else
    {
        const size_t expected_utfwords = simdutf::utf32_length_from_utf8(pstr, psize);

        res.resize(expected_utfwords);

        [[maybe_unused]] const auto r = simdutf::convert_utf8_to_utf32(pstr, psize, (char32_t*) res.data());
    }
#else

#if defined(_WIN32)
	const size_t size = MultiByteToWideChar(
		CP_UTF8,
		0,
		pstr,
		static_cast<int>(psize),
		0,
		0
	);

	res.resize(size);

	MultiByteToWideChar(
		CP_UTF8,
		0,
		pstr,
		static_cast<int>(psize),
		const_cast<LPWSTR>(res.data()),
		static_cast<int>(size)
	);
#else
	// By hand, not mbstowcs(): that follows the host's locale, and fails on any non-ASCII
	// byte where the locale is not UTF-8. Bytes that are not UTF-8 become the replacement character.
	const auto* p = reinterpret_cast<const unsigned char*>(pstr);
	const auto* const end = p + psize;
	while (p < end)
	{
		const uint32_t lead = *p++;
		int extra = 0;
		uint32_t c = lead;
		uint32_t smallest = 0;

		if (lead >= 0xF0 && lead <= 0xF4)      { extra = 3; c = lead & 0x07; smallest = 0x10000; }
		else if (lead >= 0xE0 && lead <= 0xEF) { extra = 2; c = lead & 0x0F; smallest = 0x800; }
		else if (lead >= 0xC2 && lead <= 0xDF) { extra = 1; c = lead & 0x1F; smallest = 0x80; }
		else if (lead >= 0x80)                 { res += static_cast<wchar_t>(0xFFFD); continue; }

		bool ok = true;
		for (int i = 0; i < extra; ++i)
		{
			if (p >= end || (*p & 0xC0) != 0x80)
			{
				ok = false;
				break;
			}
			c = (c << 6) | (*p++ & 0x3F);
		}

		if (!ok || c < smallest || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
			c = 0xFFFD;

		res += static_cast<wchar_t>(c);
	}
#endif
#endif
	return res;
}

inline std::wstring Utf8ToWstring(const std::string& p_string)
{
	return Utf8ToWstring(p_string.data(), p_string.size());
}

inline std::wstring Utf8ToWstring(const char* p_string)
{
	return Utf8ToWstring(p_string, strlen(p_string));
}

// for VST3 SDK 'TChar'
inline std::wstring ToWstring(const char16_t* p_string)
{
    std::wstring temp;
    if (p_string)
    {
        int length = 0;
        while (p_string[length])
            ++length;

        temp.assign(length, 0);

        for (int i = 0; i < temp.size(); ++i)
            temp[i] = (wchar_t)p_string[i];
    }

    return temp;
}

#ifdef _WIN32
    
    inline std::wstring ToUtf16( const std::wstring& s )
    {
        assert( sizeof(wchar_t) == 2 );
        return s;
    }

    inline std::wstring ToUtf16(const std::string& s)
    {
        return ToUtf16(Utf8ToWstring(s));
    }
#else
/*
#ifdef __INTEL__
    typedef char16_t TChar;
#else
    typedef unsigned short TChar;
#endif
 */
#if __cplusplus <= 199711L // condition for new mac
    typedef unsigned short TChar;
#else
    typedef char16_t TChar;
#endif
    
    typedef std::basic_string<TChar, std::char_traits<TChar>, std::allocator<TChar> > utf16_string;
    
    inline utf16_string ToUtf16( const std::wstring& s )
    {
        // On Mac. Wide-string is 32-bit.Lame conversion.
        utf16_string r;
        r.resize( s.size() );
        
        TChar* dest = (TChar*) r.data();
        for( size_t i = 0 ; i < s.size() ; ++i )
        {
            *dest++ = (TChar) s[i];
        }
        return r;
    }
    inline utf16_string ToUtf16( const std::string& utf8 )
    {
        const auto s = Utf8ToWstring(utf8);

        // On Mac. Wide-string is 32-bit.Lame conversion.
        utf16_string r;
        r.resize( s.size() );
        
        TChar* dest = (TChar*) r.data();
        for( size_t i = 0 ; i < s.size() ; ++i )
        {
            *dest++ = (TChar) s[i];
        }
        return r;
    }
#endif
}
}
