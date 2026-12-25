#ifndef BEER_WIN32_FILESYSTEM_POLICY_H
#define BEER_WIN32_FILESYSTEM_POLICY_H

#include <stdint.h>
#include <string.h>

/* LoadLibrary first returns modules that the process loader has already
 * published. All other names proceed through DLL search/native file opens;
 * compatibility modules are fallbacks and are not implicitly preloaded. */
static inline int beer_module_is_preloaded_system_dll(const char *lower_name)
{
    return lower_name &&
           (!strcmp(lower_name, "kernel32.dll") ||
            !strcmp(lower_name, "kernelbase.dll") ||
            !strcmp(lower_name, "user32.dll") ||
            !strcmp(lower_name, "ntdll.dll") ||
            !strcmp(lower_name, "advapi32.dll") ||
            !strcmp(lower_name, "win32u.dll") ||
            !strcmp(lower_name, "wintrust.dll"));
}

/* Beer supplies process-wide compatibility state for selected runtime APIs.
 * Their fallback is considered only after the native DLL-open path (including
 * guest hooks) declines the module, and before loading an incompatible second
 * implementation from a host-visible file. */
static inline int beer_module_prefers_compat_fallback(const char *lower_name)
{
    return lower_name &&
           (!strcmp(lower_name, "steam_api64.dll") ||
            !strcmp(lower_name, "steamclient64.dll"));
}

/* Some compatibility modules use a backing PE only for module/file identity.
 * They must never execute as guest code: their exports are implemented by Beer
 * and loading a second runtime creates two conflicting process-wide clients. */
static inline int beer_module_may_execute_guest_image(const char *lower_name)
{
    return lower_name && strcmp(lower_name, "steamclient64.dll");
}

/* Identity-backed compatibility modules expose a byte-identical backing PE at
 * their advertised path while Beer owns execution of their exports. An exact
 * path request may return that identity, unlike an ordinary basename facade. */
static inline int beer_module_has_compat_file_identity(const char *lower_name)
{
    return lower_name && !strcmp(lower_name, "steamclient64.dll");
}

/* Steam's overlay renderer, which third-party Steam loaders (OnlineFix's SteamOverlay64.dll) open from the Steam
 * folder only to check that it loads, never calling into it, and quit when it does not ("Failed to load steam
 * overlay dll"). Beer has no Steam installation to provide it. When the requested file cannot be loaded, an empty
 * stand-in module satisfies the request; a real file at the path is always loaded first, so this never hides one. */
static inline int beer_module_stand_in_when_missing(const char *lower_name)
{
    return lower_name && (!strcmp(lower_name, "gameoverlayrenderer64.dll") ||
                          !strcmp(lower_name, "gameoverlayrenderer.dll"));
}

/* An explicit DOS/UNC path is an instruction to load that image, not a module
 * basename search. Compatibility fallbacks may satisfy unresolved basename
 * requests, but must never replace a caller-selected application file. */
static inline int beer_module_path_is_explicit(const char *name)
{
    return name && (strchr(name, '\\') || strchr(name, '/') ||
                    (name[0] && name[1] == ':'));
}

/* An explicit Windows system-directory path identifies the runtime DLL even
 * when an application-local proxy with the same basename is already loaded.
 * Windows can therefore keep both module identities distinct. Normalize only
 * ASCII case and slash direction here; actual file lookup remains elsewhere. */
static inline int beer_module_path_is_system_directory(const char *name)
{
    if (!name) return 0;
    char normalized[512];
    size_t length = strlen(name);
    if (length >= sizeof(normalized)) return 0;
    for (size_t i = 0; i <= length; ++i) {
        char c = name[i];
        if (c == '/') c = '\\';
        if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        normalized[i] = c;
    }
    return !strncmp(normalized, "c:\\windows\\system32\\", 20) ||
           !strncmp(normalized, "c:\\windows\\syswow64\\", 20);
}

/* A compatibility module may satisfy an unresolved basename search, but an
 * explicit path selects a concrete file. Returning a facade for that request
 * would violate Windows loader identity and hide application-local proxies. */
static inline int beer_module_may_use_compat_fallback(const char *name,
                                                       const char *lower_name)
{
    return !beer_module_path_is_explicit(name) &&
           beer_module_prefers_compat_fallback(lower_name);
}

/* Static imports use normal application-directory search unless the module is
 * already a process-owned KnownDLL identity or an API-set contract. Having a
 * Beer implementation for one imported symbol does not suppress a local proxy
 * DLL: Windows loads the module first and only then binds its exports. */
static inline int beer_module_may_load_application_local(const char *lower_name)
{
    return lower_name &&
           !beer_module_is_preloaded_system_dll(lower_name) &&
           strncmp(lower_name, "api-ms-", 7) &&
           strncmp(lower_name, "ext-ms-", 7);
}

/* These names belong to the Windows runtime rather than the application DLL
 * search directory. A guest PE already loaded for one of them remains valid,
 * but an unresolved name falls back to Beer's process runtime instead of a
 * protector's application-private virtual filesystem. */
static inline int beer_module_is_windows_runtime_dll(const char *lower_name)
{
    static const char *const names[] = {
        "kernel32.dll", "kernelbase.dll", "user32.dll", "ntdll.dll",
        "advapi32.dll", "win32u.dll", "gdi32.dll", "shell32.dll",
        "ole32.dll", "oleaut32.dll", "comctl32.dll", "uxtheme.dll",
        "dwmapi.dll", "msimg32.dll", "shlwapi.dll", "shfolder.dll",
        "version.dll", "setupapi.dll", "comdlg32.dll", "imm32.dll",
        "winmm.dll", "hid.dll", "crypt32.dll", "psapi.dll", "ws2_32.dll", "cabinet.dll"
    };
    if (!lower_name) return 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (!strcmp(lower_name, names[i])) return 1;
    return !strncmp(lower_name, "api-ms-", 7) ||
           !strncmp(lower_name, "ext-ms-", 7);
}

/* GUID bytes use the in-memory Win32 layout: Data1/Data2/Data3 are little
 * endian, while Data4 is stored in declaration order. */
static inline int beer_guid_equal(const void *value, const uint8_t expected[16])
{
    return value && memcmp(value, expected, 16) == 0;
}

typedef enum BeerKnownFolder {
    BEER_KNOWN_FOLDER_UNKNOWN = 0,
    BEER_KNOWN_FOLDER_PROFILE,
    BEER_KNOWN_FOLDER_DOCUMENTS,
    BEER_KNOWN_FOLDER_SAVED_GAMES,
    BEER_KNOWN_FOLDER_ROAMING_APPDATA,
    BEER_KNOWN_FOLDER_LOCAL_APPDATA,
    BEER_KNOWN_FOLDER_PROGRAM_DATA,
    BEER_KNOWN_FOLDER_PUBLIC,
    BEER_KNOWN_FOLDER_PUBLIC_DOCUMENTS
} BeerKnownFolder;

/* KNOWNFOLDERID values (knownfolders.h): Profile {5E6C858F-0E22-4760-9AFE-EA3317B67173}, Documents
 * {FDD39AD0-238F-46AF-ADB4-6C85480369C7}, SavedGames {4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}, RoamingAppData
 * {3EB685DB-65F9-4CF6-A03A-E3EF65729F3D}, LocalAppData {F1B32785-6FBA-4FCF-9D55-7B8E7F157091}, ProgramData
 * {62AB5D82-FDC1-4DC3-A9DD-070D1D495D97}, Public {DFDF76A2-C82A-4D63-906A-5644AC457385}, PublicDocuments
 * {ED4824AF-DCE4-45A8-81E2-FC7965083634} (xgameruntime.dll uses its path without checking the result). Four of these were wrong, so SHGetKnownFolderPath answered "not found"
 * and Unreal Engine saved next to the executable instead of %LOCALAPPDATA% (Stellar Blade). */
static inline BeerKnownFolder beer_classify_known_folder(const void *rfid)
{
    static const uint8_t profile[16] =
        {0x8f,0x85,0x6c,0x5e,0x22,0x0e,0x60,0x47,0x9a,0xfe,0xea,0x33,0x17,0xb6,0x71,0x73};
    static const uint8_t documents[16] =
        {0xd0,0x9a,0xd3,0xfd,0x8f,0x23,0xaf,0x46,0xad,0xb4,0x6c,0x85,0x48,0x03,0x69,0xc7};
    static const uint8_t saved_games[16] =
        {0xff,0x32,0x5c,0x4c,0x9d,0xbb,0xb0,0x43,0xb5,0xb4,0x2d,0x72,0xe5,0x4e,0xaa,0xa4};
    static const uint8_t roaming[16] =
        {0xdb,0x85,0xb6,0x3e,0xf9,0x65,0xf6,0x4c,0xa0,0x3a,0xe3,0xef,0x65,0x72,0x9f,0x3d};
    static const uint8_t local[16] =
        {0x85,0x27,0xb3,0xf1,0xba,0x6f,0xcf,0x4f,0x9d,0x55,0x7b,0x8e,0x7f,0x15,0x70,0x91};
    static const uint8_t program_data[16] =
        {0x82,0x5d,0xab,0x62,0xc1,0xfd,0xc3,0x4d,0xa9,0xdd,0x07,0x0d,0x1d,0x49,0x5d,0x97};

    if (beer_guid_equal(rfid, profile)) return BEER_KNOWN_FOLDER_PROFILE;
    if (beer_guid_equal(rfid, documents)) return BEER_KNOWN_FOLDER_DOCUMENTS;
    if (beer_guid_equal(rfid, saved_games)) return BEER_KNOWN_FOLDER_SAVED_GAMES;
    if (beer_guid_equal(rfid, roaming)) return BEER_KNOWN_FOLDER_ROAMING_APPDATA;
    if (beer_guid_equal(rfid, local)) return BEER_KNOWN_FOLDER_LOCAL_APPDATA;
    static const uint8_t public_folder[16] =
        {0xa2,0x76,0xdf,0xdf,0x2a,0xc8,0x63,0x4d,0x90,0x6a,0x56,0x44,0xac,0x45,0x73,0x85};
    static const uint8_t public_documents[16] =
        {0xaf,0x24,0x48,0xed,0xe4,0xdc,0xa8,0x45,0x81,0xe2,0xfc,0x79,0x65,0x08,0x36,0x34};
    if (beer_guid_equal(rfid, program_data)) return BEER_KNOWN_FOLDER_PROGRAM_DATA;
    if (beer_guid_equal(rfid, public_folder)) return BEER_KNOWN_FOLDER_PUBLIC;
    if (beer_guid_equal(rfid, public_documents)) return BEER_KNOWN_FOLDER_PUBLIC_DOCUMENTS;
    return BEER_KNOWN_FOLDER_UNKNOWN;
}

/* A Win32 read-only OPEN_EXISTING request may be satisfied through an
 * installed native NT file hook before Beer falls back to the host filesystem.
 * Mutating opens remain on the ordinary path until virtual write-through has
 * a complete handle-lifetime implementation. */
/* Whether a CreateFile access mask asks for write / read access. Besides the GENERIC_* bits, the specific file
 * rights count: FILE_GENERIC_WRITE (0x120116 = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
 * FILE_WRITE_ATTRIBUTES | ...) carries no GENERIC_WRITE bit, and treating it as read-only opened Ghost of Tsushima's
 * save files read-only (every save write failed). */
static inline int beer_access_wants_write(uint32_t access)
{
    return (access & (0x40000000u /* GENERIC_WRITE */ | 0x10000000u /* GENERIC_ALL */ |
                      0x00000002u /* FILE_WRITE_DATA */ | 0x00000004u /* FILE_APPEND_DATA */)) != 0;
}
static inline int beer_access_wants_read(uint32_t access)
{
    return (access & (0x80000000u /* GENERIC_READ */ | 0x10000000u /* GENERIC_ALL */ |
                      0x00000001u /* FILE_READ_DATA */)) != 0;
}

static inline int beer_file_open_may_use_native_hook(uint32_t access,
                                                      uint32_t creation)
{
    return creation == 3u && !beer_access_wants_write(access);
}

static inline int beer_creation_disposition_flags(uint32_t creation,
                                                   int *add_flags)
{
    enum {
        BEER_O_CREAT = 1 << 0,
        BEER_O_EXCL = 1 << 1,
        BEER_O_TRUNC = 1 << 2
    };
    if (!add_flags) return 0;
    switch (creation) {
    case 1: *add_flags = BEER_O_CREAT | BEER_O_EXCL; return 1; /* CREATE_NEW */
    case 2: *add_flags = BEER_O_CREAT | BEER_O_TRUNC; return 1; /* CREATE_ALWAYS */
    case 3: *add_flags = 0; return 1;                            /* OPEN_EXISTING */
    case 4: *add_flags = BEER_O_CREAT; return 1;                 /* OPEN_ALWAYS */
    case 5: *add_flags = BEER_O_TRUNC; return 1;                 /* TRUNCATE_EXISTING */
    default: *add_flags = 0; return 0;
    }
}

#endif
