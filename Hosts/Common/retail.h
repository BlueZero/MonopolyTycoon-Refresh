#ifndef REFRESH_RETAIL_H
#define REFRESH_RETAIL_H

/* The original launcher and registry are replaced by the private configuration. */
static LONG WINAPI host_SHGetValueA(HKEY root, const char *path, const char *key, DWORD *type, void *out, DWORD *size)
{
    const char *value = NULL;
    if (!strcasecmp(path, "Software\\Infogrames Interactive\\Monopoly Tycoon")) {
        if (!strcasecmp(key, "Language") || !strcasecmp(key, "DefaultBoard")) value = "gb";
        if (!strcasecmp(key, "Setup")) value = "Max";
        if (!strcasecmp(key, "Path")) value = "C:\\Tycoon";
    }
    if (!value) { host_log("Registry value unavailable\n"); return ERROR_FILE_NOT_FOUND; }
    if (type) *type = REG_SZ;
    if (!size) return out ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
    size_t available = *size;
    *size = strlen(value) + 1;
    if (out && available < *size) return ERROR_MORE_DATA;
    if (out) memcpy(out, value, *size);
    return ERROR_SUCCESS;
}
static LONG WINAPI host_RegOpenKeyExA(HKEY root, const char *name, DWORD options, REGSAM access, HKEY *out)
{
    host_log("No system registry\n");
    *out = NULL;
    return ERROR_FILE_NOT_FOUND;
}
static unsigned com_depth;
static HRESULT WINAPI host_CoInitialize(void *reserved) { return com_depth++ ? S_FALSE : S_OK; }
static void WINAPI host_CoUninitialize(void) { if (com_depth) com_depth--; }
static HRESULT WINAPI host_CoCreateInstance(REFCLSID id, IUnknown *outer, DWORD context, REFIID iid, void **out)
{
    host_log("COM class %08lx unavailable (interface %08lx)\n", id->Data1, iid->Data1);
    *out = NULL;
    return REGDB_E_CLASSNOTREG;
}
static BOOL WINAPI host_DSETUP_11(DWORD *version, DWORD *revision)
{
    if (version) *version = 0x40008;
    if (revision) *revision = 0;
    return TRUE;
}
static INT_PTR WINAPI host_DialogBoxParamA(HINSTANCE h, const char *resource, HWND parent, DLGPROC fn, LPARAM arg)
{
    /* The native entry point selects Play (launcher command 0x42c). */
    if ((uintptr_t)resource == 0x7b && (uintptr_t)fn == 0x48ef80) {
        /* The original configuration dialog fills the mode capability table.
         * Without it, 0x4ef386 downgrades 32-bit textures before device init. */
        unsigned char (*enumerate_adapters)(void) = (void *)0x4eeae0;
        if (!enumerate_adapters()) host_fail("Cannot enumerate display adapters");
        *(DWORD *)0x86d58c = 0;
        return 2;
    }
    if ((uintptr_t)resource == 0x8e) {
        host_log("Unclean previous exit: continuing with the isolated native configuration\n");
        return 0;
    }
    host_fail("Unsupported dialog resource %p (procedure %p)", resource, fn);
}

#endif
