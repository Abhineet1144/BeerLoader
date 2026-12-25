/* Imports Chromium-based browsers (Ulaa, Chrome, Edge) reach during start-up, most of them delay-loaded without a null
 * check: a missing export makes the delay-load failure hook crash the process on purpose. Each answers as an
 * unelevated, stand-alone, workgroup desktop would, or reports "not available" where the feature has no equivalent
 * (the browser falls back). Included from loader.c after win32_missing_exports.inc. */

#define BEER_E_FAIL         0x80004005u
#define BEER_E_NOTIMPL      0x80004001u
#define BEER_REGDB_E_CLASSNOTREG 0x80040154u

static u64 beer_compat_tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)ts.tv_nsec / 1000000u;
}

/* ---- userenv ---- */
static u64 __attribute__((ms_abi)) beer_GetProfileType(u32 *type) { if (!type) { g_last_error = 87; return 0; } *type = 0; return 1; }
static u64 __attribute__((ms_abi)) beer_CreateEnvironmentBlock(void **env, u64 token, u32 inherit)
{
    (void)token; (void)inherit;
    if (!env) { g_last_error = 87; return 0; }
    *env = (void *)(uintptr_t)impl_GetEnvironmentStringsW();
    return *env != NULL;
}
static u64 __attribute__((ms_abi)) beer_DestroyEnvironmentBlock(void *env) { return env ? impl_FreeEnvironmentStrings((u64)(uintptr_t)env) : 0; }
static u64 __attribute__((ms_abi)) beer_EnterCriticalPolicySection(u32 machine) { (void)machine; return 0x5001; }
static u64 __attribute__((ms_abi)) beer_LeaveCriticalPolicySection(u64 handle) { (void)handle; return 1; }

/* ---- secur32 ---- */
static u64 __attribute__((ms_abi)) beer_GetUserNameExW(u32 format, u16 *buffer, u32 *size)
{
    static const u16 sam[] = {'B','E','E','R','-','P','C','\\','P','l','a','y','e','r',0};     /* NameSamCompatible */
    static const u16 plain[] = {'P','l','a','y','e','r',0};
    const u16 *text = format == 2 ? sam : plain;
    u32 length = 0;
    while (text[length]) ++length;
    if (!size) { g_last_error = 87; return 0; }
    if (!buffer || *size < length + 1) { *size = length + 1; g_last_error = 234; return 0; }
    memcpy(buffer, text, (length + 1) * sizeof(u16));
    *size = length;
    return 1;
}

/* ---- dwmapi: no compositor frame control; callers use their plain non-client frame ---- */
/* All margins -1: the whole client area is glass, so the alpha of the window's own swap chain counts. */
static void beer_window_set_glass(u64 hwnd, int glass);
static u64 __attribute__((ms_abi)) beer_DwmExtendFrameIntoClientArea(u64 hwnd, const void *margins)
{
    if (!margins) return 0x80070057u;                                  /* E_INVALIDARG */
    s32 m[4];
    memcpy(m, margins, sizeof(m));
    beer_window_set_glass(hwnd, m[0] == -1 && m[1] == -1 && m[2] == -1 && m[3] == -1);
    return 0;
}
static u64 __attribute__((ms_abi)) beer_DwmSetWindowAttribute(u64 hwnd, u32 attribute, const void *value, u32 size)
    { (void)hwnd; (void)attribute; (void)value; (void)size; return 0; }
static u64 __attribute__((ms_abi)) beer_DwmGetWindowAttribute(u64 hwnd, u32 attribute, void *value, u32 size)
    { (void)hwnd; (void)attribute; (void)value; (void)size; return BEER_E_FAIL; }
static u64 __attribute__((ms_abi)) beer_DwmDefWindowProc(u64 hwnd, u32 message, u64 wparam, u64 lparam, u64 *result)
    { (void)hwnd; (void)message; (void)wparam; (void)lparam; (void)result; return 0; }
static u64 __attribute__((ms_abi)) beer_DwmGetCompositionTimingInfo(u64 hwnd, void *info) { (void)hwnd; (void)info; return BEER_E_FAIL; }

/* ---- crypt32 DPAPI ----
 * Beer has no DPAPI master key or logon secret, so CryptProtectData wraps the bytes in a "BEERDP01" container
 * (not encrypted). It round-trips for the same user, which is all Chromium's OSCrypt needs to keep its profile key. */
typedef struct { u32 size; u32 pad; u8 *data; } BeerDataBlob;
static u64 __attribute__((ms_abi)) beer_CryptProtectData(const BeerDataBlob *in, const u16 *description, const BeerDataBlob *entropy,
                                                         void *reserved, void *prompt, u32 flags, BeerDataBlob *out)
{
    (void)description; (void)entropy; (void)reserved; (void)prompt; (void)flags;
    if (!in || !out || (in->size && !in->data)) { g_last_error = 87; return 0; }
    u8 *block = (u8 *)(uintptr_t)impl_LocalAlloc(0x40, 8u + in->size);
    if (!block) { g_last_error = 8; return 0; }
    memcpy(block, "BEERDP01", 8);
    if (in->size) memcpy(block + 8, in->data, in->size);
    out->size = 8u + in->size;
    out->data = block;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_CryptUnprotectData(const BeerDataBlob *in, u16 **description, const BeerDataBlob *entropy,
                                                           void *reserved, void *prompt, u32 flags, BeerDataBlob *out)
{
    (void)entropy; (void)reserved; (void)prompt; (void)flags;
    if (!in || !out || !in->data || in->size < 8 || memcmp(in->data, "BEERDP01", 8)) { g_last_error = 13; return 0; }   /* ERROR_INVALID_DATA */
    u8 *plain = (u8 *)(uintptr_t)impl_LocalAlloc(0x40, in->size - 8u ? in->size - 8u : 1u);
    if (!plain) { g_last_error = 8; return 0; }
    memcpy(plain, in->data + 8, in->size - 8u);
    if (description) *description = (u16 *)(uintptr_t)impl_LocalAlloc(0x40, sizeof(u16));
    out->size = in->size - 8u;
    out->data = plain;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_CryptProtectMemory(void *data, u32 size, u32 flags) { (void)data; (void)size; (void)flags; return 1; }

/* ---- shell32 / shlwapi ---- */
static u64 __attribute__((ms_abi)) beer_SHQueryUserNotificationState(u32 *state) { if (!state) return 0x80070057u; *state = 5; return 0; }   /* QUNS_ACCEPTS_NOTIFICATIONS */
static u64 __attribute__((ms_abi)) beer_SHParseDisplayName(const u16 *name, void *bind, void **pidl, u32 attrs, u32 *out_attrs)
    { (void)name; (void)bind; (void)attrs; (void)out_attrs; if (pidl) *pidl = NULL; return BEER_E_FAIL; }
static u64 __attribute__((ms_abi)) beer_SHGetStockIconInfo(u32 id, u32 flags, void *info) { (void)id; (void)flags; (void)info; return BEER_E_FAIL; }
static u64 __attribute__((ms_abi)) beer_SHAppBarMessage(u32 message, void *data) { (void)message; (void)data; return 0; }
static u64 __attribute__((ms_abi)) beer_SHOpenFolderAndSelectItems(const void *folder, u32 count, const void *items, u32 flags)
    { (void)folder; (void)count; (void)items; (void)flags; return BEER_E_FAIL; }
static u64 __attribute__((ms_abi)) beer_SHOpenWithDialog(u64 parent, const void *info) { (void)parent; (void)info; return BEER_E_FAIL; }
static u64 __attribute__((ms_abi)) beer_AssocQueryStringW(u32 flags, u32 string, const u16 *association, const u16 *extra,
                                                          u16 *out, u32 *size)
    { (void)flags; (void)string; (void)association; (void)extra; (void)out; (void)size; return 0x80070483u; }   /* ERROR_NO_ASSOCIATION */

/* ---- user32 ---- */
static u64 __attribute__((ms_abi)) beer_AddClipboardFormatListener(u64 hwnd) { (void)hwnd; return 1; }
static u64 __attribute__((ms_abi)) beer_AllowSetForegroundWindow(u32 pid) { (void)pid; return 1; }
static u64 __attribute__((ms_abi)) beer_GetCaretBlinkTime(void) { return 530; }
static u64 __attribute__((ms_abi)) beer_GetGuiResources(u64 process, u32 flags) { (void)process; (void)flags; return 0; }
static u64 __attribute__((ms_abi)) beer_GetLayeredWindowAttributes(u64 hwnd, u32 *key, u8 *alpha, u32 *flags)
    { (void)hwnd; (void)key; (void)alpha; (void)flags; g_last_error = 1400; return 0; }                         /* ERROR_INVALID_WINDOW_HANDLE */
static u64 __attribute__((ms_abi)) beer_GetLastInputInfo(u32 *info)
{
    if (!info || info[0] != 8) { g_last_error = 87; return 0; }
    info[1] = (u32)beer_compat_tick_ms();
    return 1;
}
static u64 __attribute__((ms_abi)) beer_GetPointerType(u32 id, u32 *type) { (void)id; (void)type; g_last_error = 1; return 0; }
static u64 __attribute__((ms_abi)) beer_GetPointerDevices(u32 *count, void *devices) { (void)devices; if (count) *count = 0; return 0; }
static u64 __attribute__((ms_abi)) beer_GetPointerDevice(u64 device, void *info) { (void)device; (void)info; return 0; }
static u64 __attribute__((ms_abi)) beer_GetPointerPenInfo(u32 id, void *info) { (void)id; (void)info; g_last_error = 1; return 0; }
static u64 __attribute__((ms_abi)) beer_CloseDesktop(u64 desktop) { (void)desktop; return 1; }
static u64 __attribute__((ms_abi)) beer_CloseWindowStation(u64 station) { (void)station; return 1; }
static u64 __attribute__((ms_abi)) beer_CreateDesktopW(const u16 *name, const u16 *device, void *mode, u32 flags, u32 access, void *security)
    { (void)name; (void)device; (void)mode; (void)flags; (void)access; (void)security; g_last_error = 5; return 0; }
static u64 __attribute__((ms_abi)) beer_CharToOemBuffW(const u16 *source, char *dest, u32 length)
{
    if (!source || !dest) { g_last_error = 87; return 0; }
    for (u32 i = 0; i < length; ++i) dest[i] = source[i] < 0x100 ? (char)source[i] : '?';
    return 1;
}
static u64 __attribute__((ms_abi)) beer_GetMenuInfo(u64 menu, void *info) { (void)menu; (void)info; return 0; }
static u64 __attribute__((ms_abi)) beer_GetClassLongPtrW(u64 hwnd, s32 index) { (void)hwnd; (void)index; return 0; }
static u64 __attribute__((ms_abi)) beer_DefRawInputProc(void *input, s32 count, u32 header_size) { (void)input; (void)count; (void)header_size; return 0; }

/* ---- ole32 ---- */
static u64 __attribute__((ms_abi)) beer_CoGetClassObject(const void *clsid, u32 context, void *server, const void *iid, void **out)
    { (void)clsid; (void)context; (void)server; (void)iid; if (out) *out = NULL; return BEER_REGDB_E_CLASSNOTREG; }
static u64 __attribute__((ms_abi)) beer_CoRegisterMessageFilter(void *filter, void **previous) { (void)filter; if (previous) *previous = NULL; return 0; }
static u64 __attribute__((ms_abi)) beer_CoAllowSetForegroundWindow(void *unknown, void *reserved) { (void)unknown; (void)reserved; return 0; }
static u64 __attribute__((ms_abi)) beer_CoRegisterInitializeSpy(void *spy, u64 *cookie) { (void)spy; if (cookie) *cookie = 1; return 0; }
static u64 __attribute__((ms_abi)) beer_CoRevokeInitializeSpy(u64 cookie) { (void)cookie; return 0; }

/* ---- advapi32 / ntdll ---- */
static u64 __attribute__((ms_abi)) beer_ConvertSidToStringSidA(const u8 *sid, char **out)
{
    if (!beer_sid_ok(sid) || !out) { g_last_error = 87; return 0; }
    char text[160];
    sid_to_text(sid, text, sizeof(text));
    char *copy = (char *)(uintptr_t)impl_LocalAlloc(0, strlen(text) + 1);
    if (!copy) { g_last_error = 8; return 0; }
    strcpy(copy, text);
    *out = copy;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_QueryServiceStatus(u64 service, void *status) { (void)service; (void)status; g_last_error = 1060; return 0; }
static u64 __attribute__((ms_abi)) beer_RtlGetLastNtStatus(void) { return 0; }

/* ---- netapi32 / wtsapi32 / wininet / winhttp / iphlpapi / dcomp ---- */
static u64 __attribute__((ms_abi)) beer_DsRoleGetPrimaryDomainInformation(const u16 *server, u32 level, void **buffer)
    { (void)server; (void)level; if (buffer) *buffer = NULL; return 1; }                                      /* not a domain member */
static void __attribute__((ms_abi)) beer_DsRoleFreeMemory(void *buffer) { (void)buffer; }
static u64 __attribute__((ms_abi)) beer_NetGetAadJoinInformation(const u16 *tenant, void **info) { (void)tenant; if (info) *info = NULL; return BEER_E_FAIL; }
static void __attribute__((ms_abi)) beer_NetFreeAadJoinInformation(void *info) { (void)info; }
static u64 __attribute__((ms_abi)) beer_NetUserGetInfo(const u16 *server, const u16 *user, u32 level, void **buffer)
    { (void)server; (void)user; (void)level; if (buffer) *buffer = NULL; return 2221; }                       /* NERR_UserNotFound */
static u64 __attribute__((ms_abi)) beer_WTSQuerySessionInformationW(u64 server, u32 session, u32 info_class, u16 **buffer, u32 *bytes)
    { (void)server; (void)session; (void)info_class; if (buffer) *buffer = NULL; if (bytes) *bytes = 0; g_last_error = 1; return 0; }
static void __attribute__((ms_abi)) beer_WTSFreeMemory(void *memory) { (void)memory; }
static u64 __attribute__((ms_abi)) beer_WTSUnRegisterSessionNotification(u64 hwnd) { (void)hwnd; return 1; }
static u64 __attribute__((ms_abi)) beer_GetUrlCacheEntryInfoExW(const u16 *url, void *info, u32 *size, u16 *redirect, u32 *redirect_size,
                                                                void *reserved, u32 flags)
    { (void)url; (void)info; (void)size; (void)redirect; (void)redirect_size; (void)reserved; (void)flags; g_last_error = 2; return 0; }
static u64 __attribute__((ms_abi)) beer_WinHttpCreateProxyResolver(u64 session, u64 *resolver) { (void)session; if (resolver) *resolver = 0; return 120; }
static u64 __attribute__((ms_abi)) beer_WinHttpGetProxyForUrlEx(u64 resolver, const u16 *url, void *options, u64 context) { (void)resolver; (void)url; (void)options; (void)context; return 120; }
static u64 __attribute__((ms_abi)) beer_WinHttpGetProxyResult(u64 resolver, void *result) { (void)resolver; (void)result; return 120; }
static void __attribute__((ms_abi)) beer_WinHttpFreeProxyResult(void *result) { (void)result; }
static u64 __attribute__((ms_abi)) beer_GetInterfaceInfo(void *info, u32 *size) { (void)info; (void)size; return 50; }       /* ERROR_NOT_SUPPORTED */
static u64 __attribute__((ms_abi)) beer_IpReleaseAddress(void *adapter) { (void)adapter; return 50; }
static u64 __attribute__((ms_abi)) beer_IpRenewAddress(void *adapter) { (void)adapter; return 50; }
static u64 __attribute__((ms_abi)) beer_if_indextoname(u32 index, char *name) { (void)index; (void)name; return 0; }
static u64 __attribute__((ms_abi)) beer_DCompositionCreateDevice(void *dxgi, const void *iid, void **out) { (void)dxgi; (void)iid; if (out) *out = NULL; return BEER_E_NOTIMPL; }
static u64 __attribute__((ms_abi)) beer_DCompositionCreateSurfaceHandle(u32 access, void *attributes, u64 *handle)
    { (void)access; (void)attributes; if (handle) *handle = 0; return BEER_E_NOTIMPL; }

/* ---- oleaut32 type libraries (Chromium resolves LoadRegTypeLib by ordinal 162 and treats failure as "no type
 * library"): a Beer prefix registers none, so each lookup reports TYPE_E_LIBNOTREGISTERED / CANTLOADLIBRARY. ---- */
#define BEER_TYPE_E_LIBNOTREGISTERED 0x8002801Du
#define BEER_TYPE_E_CANTLOADLIBRARY  0x80029C4Au
static u64 __attribute__((ms_abi)) beer_LoadRegTypeLib(const void *guid, u32 major, u32 minor, u32 lcid, void **out)
    { (void)guid; (void)major; (void)minor; (void)lcid; if (out) *out = NULL; return BEER_TYPE_E_LIBNOTREGISTERED; }
static u64 __attribute__((ms_abi)) beer_LoadTypeLib(const u16 *path, void **out)
    { (void)path; if (out) *out = NULL; return BEER_TYPE_E_CANTLOADLIBRARY; }
static u64 __attribute__((ms_abi)) beer_LoadTypeLibEx(const u16 *path, u32 kind, void **out)
    { (void)path; (void)kind; if (out) *out = NULL; return BEER_TYPE_E_CANTLOADLIBRARY; }
static u64 __attribute__((ms_abi)) beer_RegisterTypeLib(void *library, const u16 *path, const u16 *help)
    { (void)library; (void)path; (void)help; return BEER_E_FAIL; }
static u64 __attribute__((ms_abi)) beer_UnRegisterTypeLib(const void *guid, u32 major, u32 minor, u32 lcid, u32 syskind)
    { (void)guid; (void)major; (void)minor; (void)lcid; (void)syskind; return BEER_TYPE_E_LIBNOTREGISTERED; }
static u64 __attribute__((ms_abi)) beer_QueryPathOfRegTypeLib(const void *guid, u32 major, u32 minor, u32 lcid, u16 **path)
    { (void)guid; (void)major; (void)minor; (void)lcid; if (path) *path = NULL; return BEER_TYPE_E_LIBNOTREGISTERED; }

/* oleaut32 SafeArray accessors (SAFEARRAY: cDims@0 fFeatures@2 cbElements@4 cLocks@8 pvData@16) */
static u64 __attribute__((ms_abi)) beer_SafeArrayGetDim(const u8 *sa) { return sa ? *(const u16 *)sa : 0; }
static u64 __attribute__((ms_abi)) beer_SafeArrayGetElemsize(const u8 *sa) { return sa ? *(const u32 *)(sa + 4) : 0; }
static u64 __attribute__((ms_abi)) beer_SafeArrayLock(u8 *sa)
{
    if (!sa) return 0x80070057u;
    __atomic_add_fetch((u32 *)(sa + 8), 1, __ATOMIC_SEQ_CST);
    return 0;
}
static u64 __attribute__((ms_abi)) beer_SafeArrayUnlock(u8 *sa)
{
    if (!sa) return 0x80070057u;
    if (!*(u32 *)(sa + 8)) return 0x8000FFFFu;
    __atomic_sub_fetch((u32 *)(sa + 8), 1, __ATOMIC_SEQ_CST);
    return 0;
}
static u64 __attribute__((ms_abi)) beer_SafeArrayGetVartype(const u8 *sa, u16 *vt)
{
    if (!sa || !vt) return 0x80070057u;
    u16 f = *(const u16 *)(sa + 2);
    if (f & 0x80) *vt = (u16)*(const u32 *)(sa - 4);
    else if (f & 0x100) *vt = 8;
    else if (f & 0x200) *vt = 13;
    else if (f & 0x400) *vt = 9;
    else if (f & 0x800) *vt = 12;
    else return 0x80070057u;
    return 0;
}
/* VarBstrCmp: VARCMP_LT=0 EQ=1 GT=2 NULL=3 (ordinal comparison; flags/lcid ignored except NORM_IGNORECASE) */
static u64 __attribute__((ms_abi)) beer_VarBstrCmp(const u16 *a, const u16 *b, u32 lcid, u32 flags)
{
    (void)lcid;
    if (!a && !b) return 1;
    u32 la = a ? (u32)impl_SysStringLen(a) : 0, lb = b ? (u32)impl_SysStringLen(b) : 0;
    u32 n = la < lb ? la : lb;
    for (u32 i = 0; i < n; ++i) {
        u16 x = a[i], y = b[i];
        if (flags & 1) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; }
        if (x != y) return x < y ? 0 : 2;
    }
    return la == lb ? 1 : (la < lb ? 0 : 2);
}

/* user32 pointer/touch input: no touch or pen hardware is reported, but the entry points exist (Chromium resolves
 * RegisterPointerDeviceNotifications at start-up and treats a missing export as fatal). */
static u64 __attribute__((ms_abi)) beer_RegisterPointerDeviceNotifications(u64 window, u32 notify) { (void)window; (void)notify; return 1; }
static u64 __attribute__((ms_abi)) beer_pointer_unavailable(void) { g_last_error = 1168; return 0; }   /* ERROR_NOT_FOUND */
static u64 __attribute__((ms_abi)) beer_pointer_true(void) { return 1; }

/* The Beer registry never changes behind a program's back: an asynchronous change notification is accepted and its
 * event simply never fires. */
static u64 __attribute__((ms_abi)) beer_RegNotifyChangeKeyValue(u64 key, u32 subtree, u32 filter, u64 event, u32 async)
{ (void)key; (void)subtree; (void)filter; (void)event; (void)async; return 0; }

/* NtQuerySection(handle, SectionBasicInformation=0, buffer, length, *returned): { PVOID BaseAddress; ULONG Attributes;
 * LARGE_INTEGER Size } = 24 bytes. Chromium reads a shared-memory section's size this way. */
static u64 __attribute__((ms_abi)) beer_NtQuerySection(u64 handle, u32 klass, void *buffer, u64 length, u64 *returned)
{
    uint64_t size = 0; uint32_t attributes = 0;
    if (!beer_nt_section_query(handle, &size, &attributes)) return 0xC0000008u;       /* STATUS_INVALID_HANDLE */
    if (klass != 0) return 0xC0000003u;                                                /* STATUS_INVALID_INFO_CLASS */
    if (!buffer || length < 24) return 0xC0000004u;                                    /* STATUS_INFO_LENGTH_MISMATCH */
    u8 *out = buffer;
    memset(out, 0, 24);
    *(u32 *)(out + 8) = attributes;
    *(u64 *)(out + 16) = size;
    if (returned) *returned = 24;
    return 0;
}

/* Accessibility event notification has no listeners; application restart registration is accepted and never used. */
static void __attribute__((ms_abi)) beer_NotifyWinEvent(u32 event, u64 window, s32 object, s32 child)
{ (void)event; (void)window; (void)object; (void)child; }
static u64 __attribute__((ms_abi)) beer_RegisterApplicationRestart(const u16 *command_line, u32 flags)
{ (void)command_line; (void)flags; return 0; }                         /* S_OK */
static u64 __attribute__((ms_abi)) beer_UnregisterApplicationRestart(void) { return 0; }

/* The keyboard layout is always US English (KLID 00000409). */
static u64 __attribute__((ms_abi)) beer_GetKeyboardLayoutNameW(u16 *name)
{
    static const char klid[] = "00000409";
    if (!name) { g_last_error = 87; return 0; }
    for (int i = 0; i < 9; ++i) name[i] = (u8)klid[i];
    return 1;
}
static u64 __attribute__((ms_abi)) beer_GetKeyboardLayoutNameA(char *name)
{
    if (!name) { g_last_error = 87; return 0; }
    memcpy(name, "00000409", 9);
    return 1;
}

/* Beer runs every window at 96 DPI: the per-DPI metric query is the plain one. */
static u64 __attribute__((ms_abi)) beer_GetSystemMetricsForDpi(s32 index, u32 dpi)
{ (void)dpi; return impl_GetSystemMetrics(index); }
/* Power-setting notifications are accepted (a fake registration handle) and never delivered. */
static u64 __attribute__((ms_abi)) beer_RegisterPowerSettingNotification(u64 recipient, const void *guid, u32 flags)
{ (void)recipient; (void)guid; (void)flags; return 0x7f0000a0u; }
static u64 __attribute__((ms_abi)) beer_UnregisterPowerSettingNotification(u64 handle) { (void)handle; return 1; }

/* oleacc.dll (MSAA): Beer has no accessibility clients, so every request fails cleanly with E_NOTIMPL and null outputs. */
static u64 __attribute__((ms_abi)) beer_CreateStdAccessibleObject(u64 window, s32 object, const void *iid, u64 *out)
{ (void)window; (void)object; (void)iid; if (out) *out = 0; return 0x80004001u; }
static u64 __attribute__((ms_abi)) beer_AccessibleObjectFromWindow(u64 window, u32 object, const void *iid, u64 *out)
{ (void)window; (void)object; (void)iid; if (out) *out = 0; return 0x80004001u; }
static u64 __attribute__((ms_abi)) beer_AccessibleObjectFromPoint(u64 point, u64 *out, void *child)
{ (void)point; (void)child; if (out) *out = 0; return 0x80004001u; }
static u64 __attribute__((ms_abi)) beer_AccessibleChildren(u64 container, s32 start, s32 count, void *array, s32 *obtained)
{ (void)container; (void)start; (void)count; (void)array; if (obtained) *obtained = 0; return 0x80004001u; }
static u64 __attribute__((ms_abi)) beer_LresultFromObject(const void *iid, u64 wparam, u64 object)
{ (void)iid; (void)wparam; (void)object; return 0xFFFFFFFF80004001ull; }
static u64 __attribute__((ms_abi)) beer_ObjectFromLresult(u64 lresult, const void *iid, u64 wparam, u64 *out)
{ (void)lresult; (void)iid; (void)wparam; if (out) *out = 0; return 0x80004001u; }
static u64 __attribute__((ms_abi)) beer_WindowFromAccessibleObject(u64 object, u64 *window)
{ (void)object; if (window) *window = 0; return 0x80004001u; }

/* user32 queries Chromium resolves at start-up (all answer for a single, non-rotating, 96 DPI desktop). */
static u64 __attribute__((ms_abi)) beer_IsWindowArranged(u64 window) { (void)window; return 0; }
static u64 __attribute__((ms_abi)) beer_GetCurrentInputMessageSource(u32 *source)
{ if (!source) { g_last_error = 87; return 0; } source[0] = 2; source[1] = 1; return 1; }   /* IMDT_MOUSE, IMO_HARDWARE */
static u64 __attribute__((ms_abi)) beer_GetAutoRotationState(u32 *state)
{ if (!state) { g_last_error = 87; return 0; } *state = 0x10; return 1; }                  /* AR_NOSENSOR */
static u64 __attribute__((ms_abi)) beer_ShutdownBlockReason(u64 window, const u16 *reason) { (void)window; (void)reason; return 1; }
static u64 __attribute__((ms_abi)) beer_GetWindowDpiAwarenessContext(u64 window) { (void)window; return (u64)-4; }
static u64 __attribute__((ms_abi)) beer_SetThreadDpiAwarenessContext(u64 context) { (void)context; return (u64)-4; }
static u64 __attribute__((ms_abi)) beer_SystemParametersInfoForDpi(u32 action, u32 parameter, void *value, u32 update, u32 dpi)
{ (void)dpi; return impl_SystemParametersInfoW(action, parameter, value, update); }
static u64 __attribute__((ms_abi)) beer_IsImmersiveProcess(u64 process) { (void)process; return 0; }
static u64 __attribute__((ms_abi)) beer_GetDisplayAutoRotationPreferences(u32 *preference)
{ if (!preference) { g_last_error = 87; return 0; } *preference = 0; return 1; }

/* imm32: no IME is installed. The remaining entry points Chromium resolves report "nothing available". */
static u64 __attribute__((ms_abi)) beer_imm_zero(void) { return 0; }
static u64 __attribute__((ms_abi)) beer_ImmGetVirtualKey(u64 window) { (void)window; return 0xE5; }   /* VK_PROCESSKEY */

/* NtQueryObject(handle, ObjectTypeInformation=2): PUBLIC_OBJECT_TYPE_INFORMATION { UNICODE_STRING TypeName; ULONG
 * Reserved[22] } = 104 bytes with the name after it. Chromium's child processes abort unless the handle they receive for
 * shared memory is a "Section". The other classes stay unimplemented. */
static const char *beer_object_type_name(u64 handle)
{
    uint64_t size; uint32_t attributes;
    if (beer_nt_section_query(handle, &size, &attributes)) return "Section";
    if (handle == (u64)-1 || handle == 0x7FF0ull || beer_proc_handle_pid(handle) > 0) return "Process";
    if (handle == (u64)-2 || thread_id_from_handle(handle) >= 0) return "Thread";
    if (beer_process_token_namespace(handle)) return "Token";
    if (event_id_from_handle(handle) >= 0) return "Event";
    if (win_mutex_id(handle) >= 0) return "Mutant";
    if (sem_id_from_handle(handle) >= 0) return "Semaphore";
    if (iocp_from_handle(handle) >= 0) return "IoCompletion";
    if (fh_get(handle) >= 0) return "File";
    return NULL;
}
/* GrantedAccess. Chromium hands files to its sandboxed processes only after checking that a read-only handle has no
 * write right, so files answer by how their descriptor is really open. */
static u32 beer_object_access(u64 handle)
{
    int fd = fh_get(handle);
    if (fd >= 0) {
        const int mode = fcntl(fd, F_GETFL) & O_ACCMODE;
        return mode == O_RDONLY ? 0x120089u : mode == O_WRONLY ? 0x120196u : 0x12019Fu;   /* FILE_GENERIC_READ, _WRITE */
    }
    BeerSectionTransfer section;
    if (beer_nt_section_export(handle, 3, &fd, &section) > 0) {
        close(fd);
        return section.restricted ? section.access : 0xF001Fu;
    }
    return 0x1F0003u;                                                                  /* every right of a waitable object */
}
static u64 __attribute__((ms_abi)) beer_NtQueryObject(u64 handle, u32 klass, void *buffer, u32 length, u32 *returned)
{
    if (klass != 0 && klass != 2) return 0xC0000002u;                                  /* STATUS_NOT_IMPLEMENTED */
    const char *name = beer_object_type_name(handle);
    if (!name) return 0xC0000008u;                                                     /* STATUS_INVALID_HANDLE */
    if (klass == 0) {                                                                  /* OBJECT_BASIC_INFORMATION */
        if (returned) *returned = 56;
        if (!buffer || length != 56) return 0xC0000004u;
        u32 *info = buffer;
        memset(info, 0, 56);
        info[0] = handle_is_inheritable(handle) ? 2 : 0;                               /* OBJ_INHERIT */
        info[1] = beer_object_access(handle);
        info[2] = info[3] = 1;                                                         /* handles, references */
        info[10] = 104u + (u32)(strlen(name) + 1) * 2u;                                /* the size class 2 needs */
        return 0;
    }
    const u32 chars = (u32)strlen(name), need = 104u + (chars + 1) * 2u;
    if (returned) *returned = need;
    if (!buffer || length < need) return 0xC0000004u;                                  /* STATUS_INFO_LENGTH_MISMATCH */
    u8 *out = buffer;
    memset(out, 0, need);
    u16 *text = (u16 *)(out + 104);
    for (u32 i = 0; i < chars; ++i) text[i] = (u8)name[i];
    *(u16 *)out = (u16)(chars * 2u);
    *(u16 *)(out + 2) = (u16)(chars * 2u + 2u);
    *(u64 *)(out + 8) = (u64)(uintptr_t)text;
    return 0;
}

/* Cycle counters: the CPU time Linux accounts to the process or thread, in time-stamp-counter ticks. Chromium's process
 * metrics treat a failing QueryProcessCycleTime as fatal. */
static u64 beer_tsc_per_ms(void)
{
    static _Atomic(u64) rate;
    u64 value = atomic_load(&rate);
    if (value) return value;
    struct timespec a, b, pause = { 0, 2000000L };
    clock_gettime(CLOCK_MONOTONIC_RAW, &a);
    const u64 first = __builtin_ia32_rdtsc();
    nanosleep(&pause, NULL);
    clock_gettime(CLOCK_MONOTONIC_RAW, &b);
    const u64 ticks = __builtin_ia32_rdtsc() - first;
    const u64 ns = (u64)(b.tv_sec - a.tv_sec) * 1000000000u + (u64)b.tv_nsec - (u64)a.tv_nsec;
    value = ns ? (u64)((unsigned __int128)ticks * 1000000u / ns) : 1;
    atomic_store(&rate, value);
    return value;
}
static u64 beer_cycles_from_clock(clockid_t clock, u64 *cycles)
{
    struct timespec used;
    if (clock_gettime(clock, &used)) { g_last_error = 6; return 0; }
    *cycles = (u64)((unsigned __int128)((u64)used.tv_sec * 1000000000u + (u64)used.tv_nsec) * beer_tsc_per_ms() / 1000000u);
    return 1;
}
static u64 __attribute__((ms_abi)) beer_QueryProcessCycleTime(u64 process, u64 *cycles)
{
    if (!cycles) { g_last_error = 87; return 0; }
    if (process == (u64)-1 || process == 0x7FF0ull) return beer_cycles_from_clock(CLOCK_PROCESS_CPUTIME_ID, cycles);
    BeerProc *p = beer_proc_from_handle(process);
    clockid_t clock;
    if (!p) { g_last_error = 6; return 0; }
    /* A process object outlives its process: after the exit the count stays at the last value seen. */
    if (!clock_getcpuclockid(p->pid, &clock) && beer_cycles_from_clock(clock, cycles) && *cycles > p->cycles) p->cycles = *cycles;
    *cycles = p->cycles;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_QueryThreadCycleTime(u64 thread, u64 *cycles)
{
    if (!cycles) { g_last_error = 87; return 0; }
    clockid_t clock = CLOCK_THREAD_CPUTIME_ID;
    if (thread != (u64)-2) {
        const int id = thread_id_from_handle(thread);
        if (id < 0) { g_last_error = 6; return 0; }
        WinThread *t = &g_threads[id];
        pthread_mutex_lock(&t->mtx);
        const int live = t->started && !t->done && !pthread_getcpuclockid(t->pt, &clock);
        pthread_mutex_unlock(&t->mtx);
        if (!live) { *cycles = 0; return 1; }                       /* not started, or finished (its count is gone) */
    }
    return beer_cycles_from_clock(clock, cycles);
}
/* CryptProtectMemory (above) leaves the buffer as it is, so its inverse does too. */
static u64 __attribute__((ms_abi)) beer_CryptUnprotectMemory(void *data, u32 size, u32 flags)
{ (void)flags; if (!data || size % 16u) { g_last_error = 87; return 0; } return 1; }

/* ---- The remaining (delay) imports of chrome.dll ----
 * Chromium's delay-load hook crashes on a missing export, so every import exists. Where Beer has no such feature the
 * call fails the way that API reports "not available", and the browser takes its fallback path. */
static u64 __attribute__((ms_abi)) beer_na_bool(void)    { g_last_error = 120; return 0; }        /* ERROR_CALL_NOT_IMPLEMENTED */
static u64 __attribute__((ms_abi)) beer_na_hresult(void) { return BEER_E_NOTIMPL; }
static u64 __attribute__((ms_abi)) beer_na_lstatus(void) { return 120; }
static u64 __attribute__((ms_abi)) beer_na_status(void)  { return 0xC0000002u; }                  /* STATUS_NOT_IMPLEMENTED */
static u64 __attribute__((ms_abi)) beer_na_pdh(void)     { return 0xC0000BB8u; }                  /* PDH_CSTATUS_NO_OBJECT */
static u64 __attribute__((ms_abi)) beer_na_midi(void)    { return 2; }                            /* MMSYSERR_BADDEVICEID: there are no MIDI devices */
static u64 __attribute__((ms_abi)) beer_na_socket(void)  { impl_WSASetLastError(10045); return 0xFFFFFFFFu; }   /* WSAEOPNOTSUPP */
static u64 __attribute__((ms_abi)) beer_na_jet(void)     { return (u32)-1003; }                   /* JET_errInvalidParameter */
static u64 __attribute__((ms_abi)) beer_na_hidp(void)    { return 0xC0110001u; }                  /* HIDP_STATUS_INVALID_PREPARSED_DATA */
static u64 __attribute__((ms_abi)) beer_accept(void)     { return 1; }                            /* a hint Beer needs nothing for */
static u64 __attribute__((ms_abi)) beer_zero(void)       { return 0; }

static u64 __attribute__((ms_abi)) beer_IsChild(u64 parent, u64 window)
{
    for (int depth = 0; parent && window && depth < 64; ++depth) {
        BeerWindow *w = beer_window_find(window);
        if (!beer_window_is_child(w)) return 0;                     /* owners are not parents */
        window = w->parent;
        if (window == parent) return 1;
    }
    return 0;
}
static u64 __attribute__((ms_abi)) beer_SendMessageTimeoutW(u64 window, u32 message, u64 wparam, u64 lparam, u32 flags, u32 timeout, u64 *result)
{
    (void)flags; (void)timeout;
    if (window == 0xFFFFu) { if (result) *result = 0; return 1; }   /* HWND_BROADCAST: no other top-level listeners */
    const u64 value = impl_SendMessageW(window, message, wparam, lparam);
    if (result) *result = value;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_GetScaleFactorForMonitor(u64 monitor, u32 *scale)
{ (void)monitor; if (!scale) return 0x80070057u; *scale = 100; return 0; }
static u64 __attribute__((ms_abi)) beer_PowerDeterminePlatformRoleEx(u32 version) { (void)version; return 1; }   /* PlatformRoleDesktop */
static u64 __attribute__((ms_abi)) beer_CompareObjectHandles(u64 a, u64 b) { return a == b; }
static u64 __attribute__((ms_abi)) beer_GetHandleInformation(u64 handle, u32 *flags)
{
    if (!flags || !beer_object_type_name(handle)) { g_last_error = flags ? 6 : 87; return 0; }
    *flags = handle_is_inheritable(handle) ? 1 : 0;
    return 1;
}
static u64 __attribute__((ms_abi)) beer_GetActiveProcessorCount(u32 group)
{ WIN_SYSTEM_INFO info; if (group && group != 0xFFFFu) return 0; memset(&info, 0, sizeof(info)); impl_GetSystemInfo(&info); return info.number_of_processors; }
static u64 __attribute__((ms_abi)) beer_one_group(void) { return 1; }
static u64 __attribute__((ms_abi)) beer_GetFirmwareType(u32 *type) { if (!type) { g_last_error = 87; return 0; } *type = 2; return 1; }   /* UEFI */
static u64 __attribute__((ms_abi)) beer_ProcessIdToSessionId(u32 pid, u32 *session)
{ (void)pid; if (!session) { g_last_error = 87; return 0; } *session = 1; return 1; }
static u64 __attribute__((ms_abi)) beer_GetProcessHandleCount(u64 process, u32 *count)
{ (void)process; if (!count) { g_last_error = 87; return 0; } *count = 256; return 1; }
static u64 __attribute__((ms_abi)) beer_IsValidAcl(const u8 *acl) { return acl && acl[0] >= 2 && acl[0] <= 4 && *(const u16 *)(acl + 2) >= 8; }
static u64 __attribute__((ms_abi)) beer_GetAce(const u8 *acl, u32 index, const u8 **ace)
{
    if (!beer_IsValidAcl(acl) || !ace || index >= *(const u16 *)(acl + 4)) { g_last_error = 87; return 0; }
    const u8 *p = acl + 8, *end = acl + *(const u16 *)(acl + 2);
    for (u32 i = 0; p + 4 <= end; ++i, p += *(const u16 *)(p + 2)) {
        if (*(const u16 *)(p + 2) < 4) break;
        if (i == index) { *ace = p; return 1; }
    }
    g_last_error = 87;
    return 0;
}
/* PropVariantCopy: plain values and strings; other owning types are refused rather than shared. */
static u64 __attribute__((ms_abi)) beer_PropVariantCopy(u8 *target, const u8 *source)
{
    if (!target || !source) return 0x80070057u;
    const u16 type = *(const u16 *)source;
    if (type != 30 && type != 31 && (type > 23 && type != 64)) return 0x80030057u;             /* STG_E_INVALIDPARAMETER */
    if (type == 8 || type == 9 || type == 12 || type == 13) return 0x80030057u;
    memcpy(target, source, 24);
    if (type == 30 || type == 31) {
        const u8 *text = *(const u8 *const *)(source + 8);
        size_t bytes = 0;
        if (!text) return 0;
        if (type == 30) bytes = strlen((const char *)text) + 1;
        else { while (*(const u16 *)(text + bytes)) bytes += 2; bytes += 2; }
        void *copy = (void *)(uintptr_t)impl_CoTaskMemAlloc(bytes);
        if (!copy) { memset(target, 0, 24); return 0x8007000Eu; }
        memcpy(copy, text, bytes);
        *(void **)(target + 8) = copy;
    }
    return 0;
}
static u64 __attribute__((ms_abi)) beer_PathFindExtensionW(const u16 *path)
{
    const u16 *dot = NULL;
    if (!path) return 0;
    for (; *path; ++path) {
        if (*path == '.') dot = path;
        else if (*path == '\\' || *path == ' ') dot = NULL;
    }
    return (u64)(uintptr_t)(dot ? dot : path);
}
static u64 __attribute__((ms_abi)) beer_SetGraphicsMode(u64 dc, s32 mode) { (void)dc; return mode == 1 || mode == 2 ? 1 : 0; }   /* was GM_COMPATIBLE */
static u64 __attribute__((ms_abi)) beer_GetWorldTransform(u64 dc, float *xform)
{ if (!dc || !xform) return 0; const float identity[6] = {1, 0, 0, 1, 0, 0}; memcpy(xform, identity, sizeof(identity)); return 1; }
static u64 __attribute__((ms_abi)) beer_na_invalid(void) { g_last_error = 120; return (u64)-1; }   /* INVALID_HANDLE_VALUE */
static u64 __attribute__((ms_abi)) beer_na_tbs(void)     { return 0x8028400Fu; }                  /* TBS_E_TPM_NOT_FOUND */
static u64 __attribute__((ms_abi)) beer_na_ncrypt(void)  { return 0x80090029u; }                  /* NTE_NOT_SUPPORTED */
