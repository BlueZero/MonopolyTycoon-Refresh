#include "host.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* The English release expects single-byte text, including pound signs. Keep
 * the game's environment private rather than handing it the user's shell. */
static const char environment[] = "SystemDrive=C:\0TEMP=C:\\Tycoon\0";
static const WCHAR extended[32] = {
    0x20ac,0x81,0x201a,0x192,0x201e,0x2026,0x2020,0x2021,0x2c6,0x2030,0x160,0x2039,0x152,0x8d,0x17d,0x8f,
    0x90,0x2018,0x2019,0x201c,0x201d,0x2022,0x2013,0x2014,0x2dc,0x2122,0x161,0x203a,0x153,0x9d,0x17e,0x178
};
static UINT WINAPI host_GetACP(void) { return 1252; }
static UINT WINAPI host_GetOEMCP(void) { return 437; }
static BOOL WINAPI host_GetCPInfo(UINT page, CPINFO *info)
{
    if (page > 3 && page != 1252 && page != 437) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    *info = (CPINFO){.MaxCharSize = 1, .DefaultChar = {'?',0}};
    return TRUE;
}
static WCHAR decode(BYTE c) { return c >= 128 && c < 160 ? extended[c - 128] : c; }
static int wide_size(const WCHAR *text)
{
    const WCHAR *p = text;
    while (*p) p++;
    return p - text + 1;
}
static int WINAPI host_MultiByteToWideChar(UINT page, DWORD flags, const char *src, int len, WCHAR *dst, int size)
{
    if (len < 0) len = strlen(src) + 1;
    if (!size) return len;
    if (len > size) { host_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
    for (int i = 0; i < len; i++) dst[i] = decode(src[i]);
    return len;
}
static int WINAPI host_WideCharToMultiByte(UINT page, DWORD flags, const WCHAR *src, int len, char *dst, int size,
                                           const char *fallback, BOOL *used)
{
    if (len < 0) len = wide_size(src);
    if (used) *used = FALSE;
    if (!size) return len;
    if (len > size) { host_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
    for (int i = 0; i < len; i++) {
        WCHAR c = src[i];
        if (c < 128 || (c >= 160 && c < 256)) dst[i] = c;
        else {
            int n = 0;
            while (n < 32 && extended[n] != c) n++;
            if (n == 32 && used) *used = TRUE;
            dst[i] = n == 32 ? (fallback ? *fallback : '?') : 128 + n;
        }
    }
    return len;
}
static WCHAR *WINAPI host_GetEnvironmentStringsW(void)
{
    WCHAR *out = malloc(sizeof environment * sizeof(WCHAR));
    if (out) host_MultiByteToWideChar(1252, 0, environment, sizeof environment, out, sizeof environment);
    return out;
}
static char *WINAPI host_GetEnvironmentStrings(void)
{
    char *out = malloc(sizeof environment);
    if (out) memcpy(out, environment, sizeof environment);
    return out;
}
static BOOL WINAPI host_FreeEnvironmentStringsW(WCHAR *p) { free(p); return TRUE; }
static BOOL WINAPI host_FreeEnvironmentStringsA(char *p) { free(p); return TRUE; }
static DWORD WINAPI host_GetEnvironmentVariableA(const char *name, char *out, DWORD size)
{
    size_t n = strlen(name);
    for (const char *p = environment; *p; p += strlen(p) + 1) {
        if (strncasecmp(p, name, n) || p[n] != '=') continue;
        size_t z = strlen(p + n + 1) + 1;
        if (size < z) return z;
        memcpy(out, p + n + 1, z);
        return z - 1;
    }
    host_error = ERROR_ENVVAR_NOT_FOUND;
    return 0;
}
static WCHAR mapped(WCHAR c, DWORD flags)
{
    if (flags & LCMAP_UPPERCASE) {
        if ((c >= 'a' && c <= 'z') || (c >= 0xe0 && c <= 0xfe && c != 0xf7)) return c - 32;
    } else if (flags & LCMAP_LOWERCASE) {
        if ((c >= 'A' && c <= 'Z') || (c >= 0xc0 && c <= 0xde && c != 0xd7)) return c + 32;
    }
    return c;
}
static int WINAPI host_LCMapStringW(LCID locale, DWORD flags, const WCHAR *src, int len, WCHAR *dst, int size)
{
    if (!(flags & (LCMAP_UPPERCASE | LCMAP_LOWERCASE))) { host_error = ERROR_INVALID_FLAGS; return 0; }
    if (len < 0) len = wide_size(src);
    if (!size) return len;
    if (len > size) { host_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
    for (int i = 0; i < len; i++) dst[i] = mapped(src[i], flags);
    return len;
}
static BOOL WINAPI host_GetStringTypeW(DWORD type, const WCHAR *src, int len, WORD *result)
{
    if (type != CT_CTYPE1) { host_error = ERROR_INVALID_PARAMETER; return FALSE; }
    if (len < 0) len = wide_size(src);
    for (int i = 0; i < len; i++) {
        unsigned c = src[i];
        WORD w = 0;
        if (mapped(c, LCMAP_UPPERCASE) != c) w |= C1_LOWER | C1_ALPHA;
        if (mapped(c, LCMAP_LOWERCASE) != c) w |= C1_UPPER | C1_ALPHA;
        if (c < 128) {
            if (isblank(c)) w |= C1_BLANK;
            if (iscntrl(c)) w |= C1_CNTRL;
            if (isdigit(c)) w |= C1_DIGIT;
            if (isxdigit(c)) w |= C1_XDIGIT;
            if (ispunct(c)) w |= C1_PUNCT;
            if (isspace(c)) w |= C1_SPACE;
        }
        result[i] = w;
    }
    return TRUE;
}
static int WINAPI host_CompareStringW(LCID locale, DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb)
{
    if (na < 0) na = wide_size(a) - 1;
    if (nb < 0) nb = wide_size(b) - 1;
    DWORD fold = flags & NORM_IGNORECASE ? LCMAP_LOWERCASE : 0;
    for (int i = 0; i < na && i < nb; i++) {
        int d = mapped(a[i], fold) - mapped(b[i], fold);
        if (d) return d < 0 ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
    }
    return na == nb ? CSTR_EQUAL : na < nb ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
}
const HostImport locale_imports[] = {
    HOST_IMPORT(GetACP), HOST_IMPORT(GetOEMCP), HOST_IMPORT(GetCPInfo), HOST_IMPORT(GetStringTypeW),
    HOST_IMPORT(MultiByteToWideChar), HOST_IMPORT(WideCharToMultiByte), HOST_IMPORT(LCMapStringW),
    HOST_IMPORT(CompareStringW), HOST_IMPORT(GetEnvironmentStringsW), HOST_IMPORT(GetEnvironmentStrings),
    HOST_IMPORT(FreeEnvironmentStringsW), HOST_IMPORT(FreeEnvironmentStringsA), HOST_IMPORT(GetEnvironmentVariableA), HOST_END
};
