/* Minimal in-memory registry: a read-only set of keys/values that make the machine look like a
 * normal Windows install (Steam client location and "running" state). Keys are matched
 * case-insensitively; Wow6432Node is folded away. Values the guest writes are not persisted. */
/* type: 1 REG_SZ (text), 3 REG_BINARY (the low bin_size bytes of qword), 4 REG_DWORD (dword), 11 REG_QWORD. */
/* Values the guest writes (RegSetValueEx) keep their data in `blob` (text types as UTF-16LE) and own path/name. A value
 * named "\x01key" only marks that an empty key exists (RegCreateKeyEx) and is invisible to queries. */
typedef struct { const char *path; const char *name; u32 type; char text[160]; u32 dword; u64 qword; u32 bin_size;
                 u8 *blob; u32 blob_size; }
    BeerRegValue;
#define BEER_REG_HIDDEN(v) ((v)->name[0] == 1)

#define BEER_REG_MAX_VALUES 2048
#define BEER_REG_MAX_HANDLES 256
/* Open key handles: BASE + 4 * slot. Windows handle values are multiples of 4 (callers use the low bits as tags). */
#define BEER_REG_HANDLE_BASE 0x71000u
static int reg_handle_slot(u32 low)
{
    if (low < BEER_REG_HANDLE_BASE || ((low - BEER_REG_HANDLE_BASE) & 3u)) return -1;
    const u32 slot = (low - BEER_REG_HANDLE_BASE) / 4u;
    return slot < BEER_REG_MAX_HANDLES ? (int)slot : -1;
}
static BeerRegValue g_reg_values[BEER_REG_MAX_VALUES];
static int g_reg_value_count;
static char g_reg_open_paths[BEER_REG_MAX_HANDLES][192];
static pthread_mutex_t g_reg_mutex = PTHREAD_MUTEX_INITIALIZER;

static void reg_add_sz(const char *path, const char *name, const char *text)
{
    if (g_reg_value_count >= BEER_REG_MAX_VALUES) return;
    BeerRegValue *v = &g_reg_values[g_reg_value_count++];
    v->path = path; v->name = name; v->type = 1;
    snprintf(v->text, sizeof(v->text), "%s", text);
}
static void reg_add_dword(const char *path, const char *name, u32 value)
{
    if (g_reg_value_count >= BEER_REG_MAX_VALUES) return;
    BeerRegValue *v = &g_reg_values[g_reg_value_count++];
    v->path = path; v->name = name; v->type = 4; v->dword = value;
}
static void reg_add_qword(const char *path, const char *name, u64 value)
{
    if (g_reg_value_count >= BEER_REG_MAX_VALUES) return;
    BeerRegValue *v = &g_reg_values[g_reg_value_count++];
    v->path = path; v->name = name; v->type = 11; v->qword = value;
}
/* REG_BINARY of 1..8 little-endian bytes. */
static void reg_add_binary(const char *path, const char *name, u64 value, u32 bytes)
{
    if (g_reg_value_count >= BEER_REG_MAX_VALUES || !bytes || bytes > 8) return;
    BeerRegValue *v = &g_reg_values[g_reg_value_count++];
    v->path = path; v->name = name; v->type = 3; v->qword = value; v->bin_size = bytes;
}
/* A value's data as RegQueryValueEx returns it (strings UTF-16 when wide); writes it to out when out is non-NULL.
 * Returns the size in bytes. */
static u32 reg_value_bytes(const BeerRegValue *v, int wide, void *out)
{
    if (v->blob) {                                       /* written by the guest */
        const int text = v->type == 1 || v->type == 2 || v->type == 7;
        if (!text || wide) { if (out && v->blob_size) memcpy(out, v->blob, v->blob_size); return v->blob_size; }
        const u32 chars = v->blob_size / 2;               /* ANSI view of a UTF-16 string */
        if (out) for (u32 c = 0; c < chars; ++c) { const u16 w = ((const u16 *)v->blob)[c]; ((char *)out)[c] = w < 0x100 ? (char)w : '?'; }
        return chars;
    }
    switch (v->type) {
    case 4:  if (out) memcpy(out, &v->dword, 4); return 4;
    case 11: if (out) memcpy(out, &v->qword, 8); return 8;
    case 3:  if (out) memcpy(out, &v->qword, v->bin_size); return v->bin_size;
    default: {
        const u32 chars = (u32)strlen(v->text) + 1;
        if (out) {
            if (wide) for (u32 c = 0; c < chars; ++c) ((u16 *)out)[c] = (u8)v->text[c];
            else memcpy(out, v->text, chars);
        }
        return chars * (wide ? 2u : 1u);
    }
    }
}
/* HKLM\\HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0: the real CPU from /proc/cpuinfo unless the
 * BEER_SPOOF_CPU_NAME / _VENDOR / _MHZ variables say otherwise (API-level only; CPUID stays native). */
static void reg_seed_hardware(void)
{
    static char name[160], vendor[64], ident[96];
    u32 mhz = 3000;
    snprintf(name, sizeof(name), "%s", "Beer Virtual CPU");
    snprintf(vendor, sizeof(vendor), "%s", "GenuineIntel");
    u32 family = 6, model = 0, stepping = 0;
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *colon = strchr(line, ':');
            if (!colon) continue;
            char *value = colon + 1;
            while (*value == ' ' || *value == '\t') ++value;
            value[strcspn(value, "\r\n")] = 0;
            if (!strncmp(line, "model name", 10)) snprintf(name, sizeof(name), "%s", value);
            else if (!strncmp(line, "vendor_id", 9)) snprintf(vendor, sizeof(vendor), "%s", value);
            else if (!strncmp(line, "cpu family", 10)) family = (u32)atoi(value);
            else if (!strncmp(line, "model\t", 6) || !strncmp(line, "model ", 6)) { if (strncmp(line, "model name", 10)) model = (u32)atoi(value); }
            else if (!strncmp(line, "stepping", 8)) stepping = (u32)atoi(value);
            else if (!strncmp(line, "cpu MHz", 7)) mhz = (u32)atoi(value);
            if (!strncmp(line, "power management", 16)) break;   /* first CPU block only */
        }
        fclose(f);
    }
    const char *spoof_name = getenv("BEER_SPOOF_CPU_NAME");
    const char *spoof_vendor = getenv("BEER_SPOOF_CPU_VENDOR");
    const char *spoof_mhz = getenv("BEER_SPOOF_CPU_MHZ");
    if (spoof_name && *spoof_name) snprintf(name, sizeof(name), "%s", spoof_name);
    if (spoof_vendor && *spoof_vendor) snprintf(vendor, sizeof(vendor), "%s", spoof_vendor);
    if (spoof_mhz && atoi(spoof_mhz) > 0) mhz = (u32)atoi(spoof_mhz);
    snprintf(ident, sizeof(ident), "%s Family %u Model %u Stepping %u",
             !strcmp(vendor, "AuthenticAMD") ? "AMD64" : "Intel64", family, model, stepping);
    const char *key = "hklm\\hardware\\description\\system\\centralprocessor\\0";
    reg_add_sz(key, "processornamestring", name);
    reg_add_sz(key, "vendoridentifier", vendor);
    reg_add_sz(key, "identifier", ident);
    reg_add_dword(key, "~mhz", mhz);
}
/* Version of a DLL in Beer's shared runtime directories (BEER_DLL_PATH, default
 * ~/.local/share/beer/runtime): the System32 of the redistributables. 0 when absent. */
static int reg_shared_runtime_version(const char *dll, u32 version[4])
{
    const char *search = getenv("BEER_DLL_PATH");
    char fallback[PATH_MAX], list[PATH_MAX * 2], path[PATH_MAX + 64];
    if (!search || !*search) {
        const char *home = getenv("HOME");
        if (!home || snprintf(fallback, sizeof(fallback), "%s/.local/share/beer/runtime", home) >= (int)sizeof(fallback))
            return 0;
        search = fallback;
    }
    snprintf(list, sizeof(list), "%s", search);
    for (char *save = NULL, *dir = strtok_r(list, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        snprintf(path, sizeof(path), "%s/%s", dir, dll);
        uint8_t *data = NULL;
        uint32_t size = 0;
        if (access(path, R_OK) || !beer_pe_version_resource(path, &data, &size)) continue;
        static const u16 root[] = { '\\', 0 };
        const void *value = NULL;
        uint32_t length = 0;
        int ok = beer_version_query(data, size, root, &value, &length) && length >= 16;
        if (ok) {
            const u8 *fixed = value;                       /* VS_FIXEDFILEINFO */
            u32 signature, ms, ls;
            memcpy(&signature, fixed, 4);
            memcpy(&ms, fixed + 8, 4);
            memcpy(&ls, fixed + 12, 4);
            ok = signature == 0xFEEF04BDu;
            version[0] = ms >> 16; version[1] = ms & 0xffff; version[2] = ls >> 16; version[3] = ls & 0xffff;
        }
        free(data);
        if (ok) return 1;
    }
    return 0;
}

/* The VC++ 2015-2022 redistributable records itself under VC\Runtimes\x64 when it installs its
 * DLLs into System32. Prerequisite checks (Unreal's bootstrap launcher, installers) read this key.
 * It is published only when the shared runtime directories really hold those DLLs, with the
 * version read from vcruntime140.dll itself. */
static void reg_seed_vc_runtime(void)
{
    static const char *const required[] = { "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll" };
    u32 version[4] = { 0 }, other[4];
    for (size_t i = 0; i < sizeof(required) / sizeof(*required); i++)
        if (!reg_shared_runtime_version(required[i], i ? other : version)) return;
    if (version[0] != 14) return;
    static const char key[] = "hklm\\software\\microsoft\\visualstudio\\14.0\\vc\\runtimes\\x64";
    static char text[48];
    snprintf(text, sizeof(text), "v%u.%u.%u.%02u", version[0], version[1], version[2], version[3]);
    reg_add_dword(key, "installed", 1);
    reg_add_sz(key, "version", text);
    reg_add_dword(key, "major", version[0]);
    reg_add_dword(key, "minor", version[1]);
    reg_add_dword(key, "bld", version[2]);
    reg_add_dword(key, "rbld", version[3]);
}

/* User-mode display driver version (win32_d3dkmt.inc): IDXGIAdapter::CheckInterfaceSupport, D3DKMT and the
 * adapter's driver key below carry the same value. */
static u64 beer_umd_driver_version(void);

/* The display adapter's driver key, seeded on first access below Control (it needs the host GPU): the
 * display-class instance and the Video key that EnumDisplayDevices' DeviceKey names hold the same driver
 * values, as on Windows: DriverDesc is the DXGI adapter description, ProviderName the vendor, MatchingDeviceId
 * the PCI id, DriverVersion the reported UMD version. */
static void reg_seed_display_driver_locked(void)
{
    static int seeded;
    if (seeded) return;
    seeded = 1;
    static char desc[160], matching[64], version[32];
    BeerHostGpuInfo gpu;
    const int have = beer_vulkan_host_gpu_info(&gpu);
    const u32 vendor = have ? gpu.vendor_id : 0x1414u;
    snprintf(desc, sizeof(desc), "%s", have ? gpu.name : "Beer Virtual D3D11 Adapter");
    snprintf(matching, sizeof(matching), "pci\\ven_%04x&dev_%04x", vendor, have ? gpu.device_id : 1u);
    const u64 umd = beer_umd_driver_version();
    snprintf(version, sizeof(version), "%u.%u.%u.%u", (u32)(umd >> 48), (u32)(umd >> 32) & 0xffffu,
             (u32)(umd >> 16) & 0xffffu, (u32)umd & 0xffffu);
    const char *provider = vendor == 0x8086u ? "Intel Corporation" : vendor == 0x10deu ? "NVIDIA"
                         : vendor == 0x1002u ? "Advanced Micro Devices, Inc." : "Beer";
    static const char *const keys[] = {
        "hklm\\system\\currentcontrolset\\control\\class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000",
        "hklm\\system\\currentcontrolset\\control\\video\\{beer0001-0000-0000-0000-000000000000}\\0000",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
        reg_add_sz(keys[i], "driverdesc", desc);
        reg_add_sz(keys[i], "providername", provider);
        reg_add_sz(keys[i], "driverversion", version);
        reg_add_sz(keys[i], "matchingdeviceid", matching);
        /* Video memory, as the display driver records it: qwMemorySize (REG_QWORD) and the older 32-bit
         * MemorySize (REG_BINARY, saturated at 4 GiB - 1). Games read it here through the adapter's driver key. */
        if (have && gpu.dedicated_video_memory) {
            reg_add_qword(keys[i], "hardwareinformation.qwmemorysize", gpu.dedicated_video_memory);
            reg_add_binary(keys[i], "hardwareinformation.memorysize",
                           gpu.dedicated_video_memory > 0xffffffffull ? 0xffffffffull : gpu.dedicated_video_memory, 4);
        }
    }
}

/* NVIDIA NGX (DLSS) core: the Windows-side nvngx.dll/_nvngx.dll that the Linux driver ships for Wine-based
 * loaders, located through HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore "FullPath" as on a Windows driver
 * install. Published only when the driver's copy exists; the path is the Linux directory through drive Z:.
 * BEER_NGX_PATH=<linux dir> overrides the search. */
static const char *g_ngx_windows_path;   /* NGX core folder as a Windows path, NULL when not found */
static void reg_seed_nvidia_ngx(void)
{
    static const char *const candidates[] = {
        "/usr/lib/x86_64-linux-gnu/nvidia/wine", "/usr/lib64/nvidia/wine", "/usr/lib/nvidia/wine",
    };
    const char *chosen = getenv("BEER_NGX_PATH");
    char probe[PATH_MAX];
    if (chosen && *chosen) {
        snprintf(probe, sizeof(probe), "%s/_nvngx.dll", chosen);
        if (access(probe, R_OK)) chosen = NULL;
    } else chosen = NULL;
    for (size_t i = 0; !chosen && i < sizeof(candidates) / sizeof(*candidates); ++i) {
        snprintf(probe, sizeof(probe), "%s/_nvngx.dll", candidates[i]);
        if (!access(probe, R_OK)) chosen = candidates[i];
    }
    if (!chosen) return;
    static char windows_path[160];
    snprintf(windows_path, sizeof(windows_path), "Z:%s", chosen);
    g_ngx_windows_path = windows_path;
    for (char *c = windows_path; *c; ++c) if (*c == '/') *c = '\\';
    reg_add_sz("hklm\\software\\nvidia corporation\\global\\ngxcore", "fullpath", windows_path);
    /* The kernel driver's service key exists on any NVIDIA install (Type 1 = kernel driver, Start 3 = demand). */
    reg_add_dword("hklm\\system\\currentcontrolset\\services\\nvlddmkm", "type", 1);
    reg_add_dword("hklm\\system\\currentcontrolset\\services\\nvlddmkm", "start", 3);
    fprintf(stderr, "[NGX] NGXCore FullPath=%s\n", windows_path);
}

/* HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion as on Windows 10 22H2 (build 19045, the version the PEB,
 * KUSER_SHARED_DATA and the version APIs report), and the DirectX version key. Engines read the build here to
 * decide OS-dependent features; the key was missing entirely. */
static void reg_seed_windows_version(void)
{
    static const char nt[] = "hklm\\software\\microsoft\\windows nt\\currentversion";
    reg_add_sz(nt, "productname", "Windows 10 Pro");
    reg_add_sz(nt, "editionid", "Professional");
    reg_add_sz(nt, "installationtype", "Client");
    reg_add_sz(nt, "currentversion", "6.3");
    reg_add_dword(nt, "currentmajorversionnumber", 10);
    reg_add_dword(nt, "currentminorversionnumber", 0);
    reg_add_sz(nt, "currentbuild", "19045");
    reg_add_sz(nt, "currentbuildnumber", "19045");
    reg_add_dword(nt, "ubr", 5371);                     /* update revision: 19045.5371 (no real install has 0) */
    reg_add_sz(nt, "displayversion", "22H2");
    reg_add_sz(nt, "releaseid", "2009");
    reg_add_sz(nt, "buildlab", "19041.vb_release.191206-1406");
    reg_add_sz(nt, "buildlabex", "19041.1.amd64fre.vb_release.191206-1406");
    reg_add_sz(nt, "lcuver", "10.0.19041.5371");
    reg_add_sz(nt, "currenttype", "Multiprocessor Free");
    reg_add_sz(nt, "systemroot", "C:\\Windows");
    reg_add_sz(nt, "pathname", "C:\\Windows");
    /* Program Files locations as a 64-bit Windows records them (Inno Setup and other installers read these; the
     * registry has no separate 32/64-bit views, so the 64-bit view's values are the ones stored). */
    static const char cv[] = "hklm\\software\\microsoft\\windows\\currentversion";
    reg_add_sz(cv, "programfilesdir", "C:\\Program Files");
    reg_add_sz(cv, "programfilesdir (x86)", "C:\\Program Files (x86)");
    reg_add_sz(cv, "programw6432dir", "C:\\Program Files");
    reg_add_sz(cv, "commonfilesdir", "C:\\Program Files\\Common Files");
    reg_add_sz(cv, "commonfilesdir (x86)", "C:\\Program Files (x86)\\Common Files");
    reg_add_sz(cv, "commonw6432dir", "C:\\Program Files\\Common Files");
    reg_add_sz(cv, "programfilespath", "C:\\Program Files");
    reg_add_sz("hklm\\software\\microsoft\\directx", "version", "4.09.00.0904");
    /* Diagnostic BEER_DSTORAGE_CPU=1: DirectStorage's documented override that keeps decompression on the CPU. */
    if (getenv("BEER_DSTORAGE_CPU"))
        reg_add_dword("hklm\\software\\microsoft\\directstorage\\overrides", "disablegpudecompression", 1);
}

/* HKLM\SOFTWARE\Microsoft\GamingServices as Gaming Services records itself: the OS version it runs on (packed
 * major.minor.build.revision, the 19045.5371 Beer reports) and its package. FH6 (GDK) reads this key. */
static void reg_seed_gaming_services(void)
{
    static char package[128];
    const char *v = getenv("BEER_GAMING_SERVICES_VERSION");
    snprintf(package, sizeof(package), "Microsoft.GamingServices_%s_x64__8wekyb3d8bbwe", v && *v ? v : "39.118.30001.0");
    static const char gs[] = "hklm\\software\\microsoft\\gamingservices";
    /* CurrentVersion / AvailableVersion are the version of the GDK runtime (xgameruntime.dll) Gaming Services
     * installed, packed as a QWORD (real Windows: 10.0.26100.9656 next to that DLL). The game's statically linked
     * GDK code compares them with the runtime it was built against and reports "older Gaming Services" when they
     * are lower. Report the xgameruntime.dll that BEER_DLL_PATH really provides; without one, keep the old value.
     * Only games run with the GDK options (manager: Xbox services) look the DLL up. */
    const char *local = getenv("BEER_GDK_LOCAL_SERVICES"), *probe = getenv("BEER_GDK_SERVICE_PROBE");
    const int gdk = (local && !strcmp(local, "1")) || (probe && !strcmp(probe, "1"));
    u32 rt[4];
    const u64 version = gdk && reg_shared_runtime_version("xgameruntime.dll", rt)
        ? ((u64)rt[0] << 48) | ((u64)rt[1] << 32) | ((u64)rt[2] << 16) | rt[3]
        : (10ull << 48) | (0ull << 32) | (19045ull << 16) | 5371ull;
    reg_add_qword(gs, "currentversion", version);
    reg_add_qword(gs, "availableversion", version);
    reg_add_sz(gs, "lastpackagename", package);
    /* BEER_GDK_LOCAL_SERVICES=1: ask the GDK runtime to run its services in-process (no Gaming Services
     * service process exists under Beer). */
    if (local && !strcmp(local, "1")) reg_add_dword(gs, "forceuselocalservices", 1);
}

/* HKLM\SOFTWARE\JavaSoft\Java Runtime Environment as a Windows JRE install records itself, so launchers that look
 * Java up in the registry (Launch4j wrappers) find one. BEER_WINDOWS_JAVA_HOME=<linux dir> picks the JRE; otherwise
 * the first jre*, then jdk*, under /mnt/<drive>/Program Files/Java is used. The path is given through drive Z:. */
static void reg_seed_windows_java(void)
{
    static char home[PATH_MAX], windows_home[PATH_MAX + 4], version[32];
    const char *chosen = getenv("BEER_WINDOWS_JAVA_HOME");
    if (chosen && *chosen) snprintf(home, sizeof(home), "%s", chosen);
    else {
        static const char *const patterns[] = { "/mnt/*/Program Files/Java/jre*", "/mnt/*/Program Files/Java/jdk*" };
        for (size_t i = 0; !home[0] && i < sizeof(patterns) / sizeof(*patterns); ++i) {
            glob_t found;
            if (glob(patterns[i], 0, NULL, &found) == 0) {
                for (size_t k = 0; k < found.gl_pathc && !home[0]; ++k) {
                    char probe[PATH_MAX];
                    snprintf(probe, sizeof(probe), "%s/bin/javaw.exe", found.gl_pathv[k]);
                    if (!access(probe, R_OK)) snprintf(home, sizeof(home), "%s", found.gl_pathv[k]);
                }
                globfree(&found);
            }
        }
    }
    if (!home[0]) return;
    const char *name = strrchr(home, '/');
    name = name ? name + 1 : home;
    while (*name && !(*name >= '0' && *name <= '9')) ++name;       /* "jre-1.8" -> "1.8", "jdk-22" -> "22" */
    const int is_kit = !strncmp(strrchr(home, '/') ? strrchr(home, '/') + 1 : home, "jdk", 3);
    snprintf(version, sizeof(version), "%s", *name ? name : "1.8");
    version[strcspn(version, "_ ")] = 0;
    static char full_version[48];
    {   /* "release" holds JAVA_VERSION="1.8.0_411": Windows installs record both 1.8 and 1.8.0_411 */
        char release[PATH_MAX + 16];
        snprintf(release, sizeof(release), "%s/release", home);
        FILE *f = fopen(release, "r");
        char line[160];
        while (f && fgets(line, sizeof(line), f))
            if (!strncmp(line, "JAVA_VERSION=\"", 14)) {
                snprintf(full_version, sizeof(full_version), "%s", line + 14);
                full_version[strcspn(full_version, "\"\r\n")] = 0;
                break;
            }
        if (f) fclose(f);
    }
    snprintf(windows_home, sizeof(windows_home), "Z:%s", home);
    for (char *c = windows_home; *c; ++c) if (*c == '/') *c = '\\';
    static char keys[4][112];
    static const char *const roots[2] = { "hklm\\software\\javasoft\\java runtime environment",
                                          "hklm\\software\\javasoft\\java development kit" };
    for (int r = 0; r < 2; ++r) {
        if (r && !is_kit) break;
        reg_add_sz(roots[r], "currentversion", version);
        snprintf(keys[2 * r], sizeof(keys[0]), "%s\\%s", roots[r], version);
        reg_add_sz(keys[2 * r], "javahome", windows_home);
        if (full_version[0] && strcmp(full_version, version)) {
            snprintf(keys[2 * r + 1], sizeof(keys[0]), "%s\\%s", roots[r], full_version);
            reg_add_sz(keys[2 * r + 1], "javahome", windows_home);
        }
    }
    fprintf(stderr, "[JAVA] Windows Java %s (%s) registered: %s\n", version, full_version, windows_home);
}

/* System fonts. DirectWrite (and so Chromium) builds its font collection from HKLM\...\Windows NT\CurrentVersion\Fonts
 * and C:\Windows\Fonts. The prefix gets a Fonts folder filled (as symbolic links) from a mounted Windows installation's
 * fonts when it has none, and every font file in it is registered under the key. */
static int reg_font_file(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".ttf") || !strcasecmp(dot, ".ttc") || !strcasecmp(dot, ".otf"));
}
static void reg_seed_fonts(void)
{
    static const char key[] = "hklm\\software\\microsoft\\windows nt\\currentversion\\fonts";
    char dir[PATH_MAX];
    if (!g_drive_c_path[0] || snprintf(dir, sizeof(dir), "%s/Windows/Fonts", g_drive_c_path) >= (int)sizeof(dir)) return;
    mkdir(dir, 0755);
    int present = 0;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) if (reg_font_file(e->d_name)) { present = 1; break; }
    if (d) closedir(d);
    if (!present) {
        static const char *const patterns[] = { "/mnt/*/Windows/Fonts/*", "/media/*/*/Windows/Fonts/*", "/run/media/*/*/Windows/Fonts/*" };
        for (size_t i = 0; i < sizeof(patterns) / sizeof(*patterns) && !present; ++i) {
            glob_t found;
            if (glob(patterns[i], 0, NULL, &found) != 0) continue;
            for (size_t k = 0; k < found.gl_pathc; ++k) {
                const char *base = strrchr(found.gl_pathv[k], '/') + 1;
                char link[PATH_MAX];
                if (!reg_font_file(base) || snprintf(link, sizeof(link), "%s/%s", dir, base) >= (int)sizeof(link)) continue;
                if (symlink(found.gl_pathv[k], link) == 0) present = 1;
            }
            globfree(&found);
        }
    }
    d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (!reg_font_file(e->d_name)) continue;
        char value[160], base[128];
        snprintf(base, sizeof(base), "%s", e->d_name);
        *strrchr(base, '.') = 0;
        snprintf(value, sizeof(value), "%s (TrueType)", base);
        reg_add_sz(key, strdup(value), e->d_name);
    }
    if (d) closedir(d);
}

/* Network parameter keys Chromium's DNS config service watches (a failed watch makes it give up on DNS entirely). */
static void reg_seed_network(void)
{
    static char host[64];
    if (gethostname(host, sizeof(host) - 1) != 0 || !host[0]) snprintf(host, sizeof(host), "BEER");
    reg_add_sz("hklm\\system\\currentcontrolset\\services\\tcpip\\parameters", "hostname", host);
    reg_add_sz("hklm\\system\\currentcontrolset\\services\\tcpip\\parameters", "domain", "");
    reg_add_sz("hklm\\system\\currentcontrolset\\services\\tcpip\\parameters", "searchlist", "");
    reg_add_sz("hklm\\system\\currentcontrolset\\services\\tcpip6\\parameters", "hostname", host);
    reg_add_dword("hklm\\system\\currentcontrolset\\services\\dnscache\\parameters", "usedomainnamedevolution", 1);
    reg_add_sz("hklm\\software\\policies\\microsoft\\windows nt\\dnsclient", "searchlist", "");
}

static void reg_seed_locked(void)
{
    if (g_reg_value_count) return;
    reg_seed_hardware();
    reg_seed_network();
    reg_seed_fonts();
    reg_seed_windows_version();
    reg_seed_gaming_services();
    reg_seed_vc_runtime();
    reg_seed_nvidia_ngx();
    {   /* Launchers look for their sibling launcher through its install folder: point it at the game directory. */
        char folder[160];
        snprintf(folder, sizeof(folder), "%s", g_exe_path ? g_exe_path : "");
        char *slash = strrchr(folder, '\\');
        if (slash) *slash = 0;
        if (folder[0]) reg_add_sz("hklm\\software\\rockstar games\\launcher", "installfolder", folder);
    }
    const char *steam_off = getenv("BEER_FAKE_STEAM_REGISTRY");
    if (steam_off && !strcmp(steam_off, "0")) return;

    char steam_root[4096], steam_exe[4096], steam_client[4096], steam_client64[4096];
    if (!beer_steam_registry_root(g_steam_api_guest_mode, g_exe_path,
                                  steam_root, sizeof(steam_root)))
        snprintf(steam_root, sizeof(steam_root), "C:\\Program Files (x86)\\Steam");
    snprintf(steam_exe, sizeof(steam_exe), "%s\\steam.exe", steam_root);
    snprintf(steam_client, sizeof(steam_client), "%s\\steamclient.dll", steam_root);
    snprintf(steam_client64, sizeof(steam_client64), "%s\\steamclient64.dll", steam_root);

    reg_add_sz("hkcu\\software\\valve\\steam", "steampath", steam_root);
    reg_add_sz("hkcu\\software\\valve\\steam", "steamexe", steam_exe);
    reg_add_sz("hkcu\\software\\valve\\steam", "language", "english");
    reg_add_dword("hkcu\\software\\valve\\steam\\activeprocess", "pid", (u32)getpid());
    reg_add_sz("hkcu\\software\\valve\\steam\\activeprocess", "steamclientdll", steam_client);
    reg_add_sz("hkcu\\software\\valve\\steam\\activeprocess", "steamclientdll64", steam_client64);
    reg_add_sz("hkcu\\software\\valve\\steam\\activeprocess", "universe", "Public");
    reg_add_sz("hklm\\software\\valve\\steam", "installpath", steam_root);
}

/* Normalise "a\\b/C" -> "a\\b\\c" appended to dst, dropping wow6432node segments. */
static void reg_append_path(char *dst, size_t cap, const char *src)
{
    size_t len = strlen(dst);
    char segment[96]; size_t s = 0;
    for (const char *c = src;; ++c) {
        if (*c == '\\' || *c == '/' || !*c) {
            segment[s] = 0;
            if (s && strcmp(segment, "wow6432node") && len + s + 2 < cap) {
                if (len) dst[len++] = '\\';
                memcpy(dst + len, segment, s); len += s; dst[len] = 0;
            }
            s = 0;
            if (!*c) break;
        } else if (s + 1 < sizeof(segment)) {
            segment[s++] = (*c >= 'A' && *c <= 'Z') ? (char)(*c + 32) : *c;
        }
    }
}

static int reg_key_path(u64 key, char *out, size_t cap)
{
    u32 low = (u32)key;
    out[0] = 0;
    if (low == 0x80000000u) { snprintf(out, cap, "hkcr"); return 1; }
    if (low == 0x80000001u) { snprintf(out, cap, "hkcu"); return 1; }
    if (low == 0x80000002u) { snprintf(out, cap, "hklm"); return 1; }
    const int slot = reg_handle_slot(low);
    if (slot >= 0 && g_reg_open_paths[slot][0]) {
        snprintf(out, cap, "%s", g_reg_open_paths[slot]);
        return 1;
    }
    return 0;
}

/* Java discovery may touch unrelated mounted volumes. Do not do it for
 * general registry traffic, including enumeration of the Software parent.
 * After the first JavaSoft access, the seeded keys enumerate normally. */
static void reg_seed_java_for_path_locked(const char *path)
{
    static int attempted;
    static const char root[] = "hklm\\software\\javasoft";
    const size_t len = sizeof(root) - 1;
    if (attempted || strncmp(path, root, len) || (path[len] && path[len] != '\\')) return;
    attempted = 1;
    reg_seed_windows_java();
}

static int reg_key_exists_locked(const char *path)
{
    if (!strcmp(path, "hkcu") || !strcmp(path, "hklm") || !strcmp(path, "hkcr")) return 1;
    size_t n = strlen(path);
    for (int i = 0; i < g_reg_value_count; ++i)
        if (!strncmp(g_reg_values[i].path, path, n) &&
            (g_reg_values[i].path[n] == 0 || g_reg_values[i].path[n] == '\\')) return 1;
    return 0;
}

/* BEER_REG_MISS_LOG=1: every distinct key or value the guest asks for that this registry does not have. */
static void reg_log_miss(const char *path, const char *value)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_REG_MISS_LOG") != NULL;
    if (!on) return;
    static char seen[512][96];
    static int seen_count;
    char key[96];
    snprintf(key, sizeof(key), "%.60s|%.30s", path, value ? value : "");
    for (int i = 0; i < seen_count; ++i) if (!strcmp(seen[i], key)) return;
    if (seen_count < 512) snprintf(seen[seen_count++], sizeof(seen[0]), "%s", key);
    fprintf(stderr, "[REG MISS] %s%s%s\n", path, value ? " : " : "", value ? value : "");
}

static u64 reg_open(u64 key, const char *subkey, u64 *result)
{
    if (result) *result = 0;
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    char path[192];
    u64 status = 6;                                       /* ERROR_INVALID_HANDLE */
    if (reg_key_path(key, path, sizeof(path))) {
        if (subkey) reg_append_path(path, sizeof(path), subkey);
        reg_seed_java_for_path_locked(path);
        if (!strncmp(path, "hklm\\system\\currentcontrolset\\control", 37)) reg_seed_display_driver_locked();
        status = 2;                                       /* ERROR_FILE_NOT_FOUND */
        if (g_reg_value_count > 0 && reg_key_exists_locked(path) && result) {
            for (int i = 0; i < BEER_REG_MAX_HANDLES; ++i)
                if (!g_reg_open_paths[i][0]) {
                    snprintf(g_reg_open_paths[i], sizeof(g_reg_open_paths[i]), "%s", path);
                    *result = BEER_REG_HANDLE_BASE + 4u * (u64)i;
                    status = 0;
                    break;
                }
        } else if (g_reg_value_count > 0 && reg_key_exists_locked(path)) {
            status = 0;
        }
        if (status == 2) reg_log_miss(path, NULL);
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}

/* The guest module (lower-case name, "game" for the executable) containing `address`, or NULL. */
static const char *beer_guest_module_of(u64 address, u64 *rva)
{
    for (int module = -1; module < g_guest_dll_count; ++module) {
        u8 *image = module < 0 ? g_img : g_guest_dlls[module].image;
        if (!image) continue;
        const NtHdrs64 *nt = (const NtHdrs64 *)(image + ((const DosHdr *)image)->lfanew);
        if (address < (u64)image || address >= (u64)image + nt->opt.sz_image) continue;
        if (rva) *rva = address - (u64)image;
        return module < 0 ? "game" : g_guest_dlls[module].name;
    }
    return NULL;
}

static u64 reg_query(u64 key, const char *name_ascii, u32 *type, void *data, u32 *size, int wide)
{
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    char path[192], lname[96];
    u64 status = 2;
    size_t i = 0;
    for (; name_ascii && name_ascii[i] && i + 1 < sizeof(lname); ++i)
        lname[i] = (name_ascii[i] >= 'A' && name_ascii[i] <= 'Z') ? (char)(name_ascii[i] + 32) : name_ascii[i];
    lname[i] = 0;
    if (!reg_key_path(key, path, sizeof(path))) status = 6;
    else for (int k = 0; k < g_reg_value_count; ++k) {
        BeerRegValue *v = &g_reg_values[k];
        if (strcmp(v->path, path) || strcmp(v->name, lname)) continue;
        u32 need = reg_value_bytes(v, wide, NULL);
        if (type) *type = v->type;
        if (size) {
            u32 have = *size;
            *size = need;
            if (data) {
                if (have < need) { status = 234; break; }   /* ERROR_MORE_DATA */
                reg_value_bytes(v, wide, data);
            }
        }
        status = 0;
        break;
    }
    if (status == 2) reg_log_miss(path, lname);
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}

static u64 reg_close(u64 key)
{
    u32 low = (u32)key;
    if (low >= 0x80000000u && low <= 0x80000005u) return 0;
    pthread_mutex_lock(&g_reg_mutex);
    u64 status = 6;
    const int slot = reg_handle_slot(low);
    if (slot >= 0 && g_reg_open_paths[slot][0]) {
        g_reg_open_paths[slot][0] = 0;
        status = 0;
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}

static void reg_narrow(const u16 *w, char *out, size_t cap)
{
    size_t i = 0;
    for (; w && w[i] && i + 1 < cap; ++i) out[i] = (char)(w[i] > 0x7f ? '?' : w[i]);
    out[i] = 0;
}

/* RegGetValueA/W: open the optional subkey, query the value, enforce the RRF_RT_* type filter. */
static u64 reg_get_value(u64 key, const char *subkey, const char *value, u32 flags, u32 *type, void *data,
                         u32 *size, int wide)
{
    u64 opened = 0, use = key, status;
    if (subkey && *subkey) {
        status = reg_open(key, subkey, &opened);
        if (status) return status;
        use = opened;
    }
    u32 found = 0;
    status = reg_query(use, value ? value : "", &found, data, size, wide);
    if (opened) reg_close(opened);
    if (status == 0) {
        if (type) *type = found;
        /* RRF_RT_REG_SZ 0x2, REG_BINARY 0x8, REG_DWORD 0x10, REG_QWORD 0x40 */
        if ((flags & 0xFFFFu) != 0 && !(found == 1 && (flags & 0x2u)) && !(found == 4 && (flags & 0x10u)) &&
            !(found == 3 && (flags & 0x8u)) && !(found == 11 && (flags & 0x40u)) && (flags & 0xFFFFu) != 0xFFFFu)
            return 1630;                                          /* ERROR_UNSUPPORTED_TYPE */
    }
    return status;
}

/* Immediate subkeys of path, derived from the stored value paths, in first-seen order. Caller holds
 * g_reg_mutex. Returns the count; names[i] point into the value paths (length in lengths[i]). */
static int reg_subkeys_locked(const char *path, const char **names, size_t *lengths, int capacity)
{
    size_t n = strlen(path);
    int count = 0;
    for (int i = 0; i < g_reg_value_count && count < capacity; ++i) {
        const char *v = g_reg_values[i].path;
        if (strncmp(v, path, n) || v[n] != '\\') continue;
        const char *child = v + n + 1;
        size_t len = strcspn(child, "\\");
        int seen = 0;
        for (int k = 0; k < count && !seen; ++k) seen = lengths[k] == len && !strncmp(names[k], child, len);
        if (!seen) { names[count] = child; lengths[count++] = len; }
    }
    return count;
}

/* RegQueryInfoKey: subkey and value counts and the largest name/data sizes (W: in characters). */
static u64 reg_query_info(u64 key, u32 *class_chars, u32 *subkeys, u32 *max_subkey, u32 *max_class,
                          u32 *values, u32 *max_value_name, u32 *max_value_data, u32 *security, u64 *last_write,
                          int wide)
{
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    char path[192];
    if (!reg_key_path(key, path, sizeof(path)) || !reg_key_exists_locked(path)) {
        pthread_mutex_unlock(&g_reg_mutex);
        return 6;                                         /* ERROR_INVALID_HANDLE */
    }
    const char *names[64];
    size_t lengths[64];
    int count = reg_subkeys_locked(path, names, lengths, 64);
    u32 longest_key = 0, value_count = 0, longest_name = 0, longest_data = 0;
    for (int k = 0; k < count; ++k) if (lengths[k] > longest_key) longest_key = (u32)lengths[k];
    for (int i = 0; i < g_reg_value_count; ++i) {
        const BeerRegValue *v = &g_reg_values[i];
        if (strcmp(v->path, path) || BEER_REG_HIDDEN(v)) continue;
        value_count++;
        if (strlen(v->name) > longest_name) longest_name = (u32)strlen(v->name);
        u32 data = reg_value_bytes(v, wide, NULL);
        if (data > longest_data) longest_data = data;
    }
    pthread_mutex_unlock(&g_reg_mutex);
    if (class_chars) *class_chars = 0;
    if (subkeys) *subkeys = (u32)count;
    if (max_subkey) *max_subkey = longest_key;
    if (max_class) *max_class = 0;
    if (values) *values = value_count;
    if (max_value_name) *max_value_name = longest_name;
    if (max_value_data) *max_value_data = longest_data;
    if (security) *security = 0;
    if (last_write) *last_write = 0;
    return 0;
}

static u64 __attribute__((ms_abi))
impl_RegQueryInfoKeyW(u64 key, u16 *class_name, u32 *class_chars, u32 *reserved, u32 *subkeys, u32 *max_subkey,
                      u32 *max_class, u32 *values, u32 *max_value_name, u32 *max_value_data, u32 *security,
                      u64 *last_write)
{
    (void)reserved;
    if (class_name && class_chars && *class_chars) class_name[0] = 0;
    return reg_query_info(key, class_chars, subkeys, max_subkey, max_class, values, max_value_name,
                          max_value_data, security, last_write, 1);
}
static u64 __attribute__((ms_abi))
impl_RegQueryInfoKeyA(u64 key, char *class_name, u32 *class_chars, u32 *reserved, u32 *subkeys, u32 *max_subkey,
                      u32 *max_class, u32 *values, u32 *max_value_name, u32 *max_value_data, u32 *security,
                      u64 *last_write)
{
    (void)reserved;
    if (class_name && class_chars && *class_chars) class_name[0] = 0;
    return reg_query_info(key, class_chars, subkeys, max_subkey, max_class, values, max_value_name,
                          max_value_data, security, last_write, 0);
}

/* RegEnumKeyEx: the index-th subkey name (names are stored lower-cased). */
static u64 reg_enum_key(u64 key, u32 index, void *name, u32 *name_chars, u64 *last_write, int wide)
{
    if (!name || !name_chars) return 87;                  /* ERROR_INVALID_PARAMETER */
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    char path[192];
    if (!reg_key_path(key, path, sizeof(path)) || !reg_key_exists_locked(path)) {
        pthread_mutex_unlock(&g_reg_mutex);
        return 6;
    }
    const char *names[64];
    size_t lengths[64];
    int count = reg_subkeys_locked(path, names, lengths, 64);
    if (index >= (u32)count) { pthread_mutex_unlock(&g_reg_mutex); return 259; }   /* ERROR_NO_MORE_ITEMS */
    size_t len = lengths[index];
    if (len + 1 > *name_chars) { pthread_mutex_unlock(&g_reg_mutex); return 234; }  /* ERROR_MORE_DATA */
    for (size_t c = 0; c < len; ++c) {
        if (wide) ((u16 *)name)[c] = (u8)names[index][c];
        else ((char *)name)[c] = names[index][c];
    }
    if (wide) ((u16 *)name)[len] = 0; else ((char *)name)[len] = 0;
    pthread_mutex_unlock(&g_reg_mutex);
    *name_chars = (u32)len;
    if (last_write) *last_write = 0;
    return 0;
}
static u64 __attribute__((ms_abi))
impl_RegEnumKeyExW(u64 key, u32 index, u16 *name, u32 *name_chars, u32 *reserved, u16 *class_name,
                   u32 *class_chars, u64 *last_write)
{
    (void)reserved;
    if (class_name && class_chars && *class_chars) { class_name[0] = 0; *class_chars = 0; }
    return reg_enum_key(key, index, name, name_chars, last_write, 1);
}
static u64 __attribute__((ms_abi))
impl_RegEnumKeyExA(u64 key, u32 index, char *name, u32 *name_chars, u32 *reserved, char *class_name,
                   u32 *class_chars, u64 *last_write)
{
    (void)reserved;
    if (class_name && class_chars && *class_chars) { class_name[0] = 0; *class_chars = 0; }
    return reg_enum_key(key, index, name, name_chars, last_write, 0);
}

/* RegEnumValue: the index-th value of the key, in table order (names are stored lower-cased). */
static u64 __attribute__((ms_abi))
impl_RegEnumValueW(u64 key, u32 index, u16 *name, u32 *name_chars, u32 *reserved, u32 *type, u8 *data, u32 *data_size)
{
    (void)reserved;
    if (!name || !name_chars) return 87;                  /* ERROR_INVALID_PARAMETER */
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    char path[192];
    if (!reg_key_path(key, path, sizeof(path)) || !reg_key_exists_locked(path)) {
        pthread_mutex_unlock(&g_reg_mutex);
        return 6;
    }
    BeerRegValue *found = NULL;
    u32 seen = 0;
    for (int k = 0; k < g_reg_value_count && !found; ++k)
        if (!strcmp(g_reg_values[k].path, path) && !BEER_REG_HIDDEN(&g_reg_values[k]) && seen++ == index) found = &g_reg_values[k];
    if (!found) { pthread_mutex_unlock(&g_reg_mutex); return 259; }                  /* ERROR_NO_MORE_ITEMS */
    size_t length = strlen(found->name);
    if (length + 1 > *name_chars) { pthread_mutex_unlock(&g_reg_mutex); return 234; } /* ERROR_MORE_DATA */
    for (size_t c = 0; c <= length; ++c) name[c] = (u8)found->name[c];
    *name_chars = (u32)length;
    u32 need = reg_value_bytes(found, 1, NULL);
    u64 status = 0;
    if (type) *type = found->type;
    if (data_size) {
        u32 have = *data_size;
        *data_size = need;
        if (data) {
            if (have < need) status = 234;
            else reg_value_bytes(found, 1, data);
        }
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}


/* ---- writing: RegCreateKeyEx / RegSetValueEx / RegDelete* (in memory for the life of the process) ---- */
static void reg_lower_name(const char *in, char *out, size_t cap)
{
    size_t i = 0;
    for (; in && in[i] && i + 1 < cap; ++i) out[i] = (in[i] >= 'A' && in[i] <= 'Z') ? (char)(in[i] + 32) : in[i];
    out[i] = 0;
}
static BeerRegValue *reg_find_locked(const char *path, const char *lname)
{
    for (int k = 0; k < g_reg_value_count; ++k)
        if (!strcmp(g_reg_values[k].path, path) && !strcmp(g_reg_values[k].name, lname)) return &g_reg_values[k];
    return NULL;
}
static void reg_free_value(BeerRegValue *v)
{
    if (v->blob) { free(v->blob); free((void *)v->path); free((void *)v->name); }
    memset(v, 0, sizeof(*v));
}
static void reg_remove_value_locked(BeerRegValue *v)
{
    BeerRegValue *last = &g_reg_values[g_reg_value_count - 1];
    reg_free_value(v);
    if (v != last) { *v = *last; memset(last, 0, sizeof(*last)); }
    --g_reg_value_count;
}
static u64 reg_set_locked(const char *path, const char *lname, u32 type, const void *data, u32 size)
{
    BeerRegValue *v = reg_find_locked(path, lname);
    if (v && !v->blob) { reg_remove_value_locked(v); v = NULL; }          /* overwrite a seeded value */
    if (!v) {
        if (g_reg_value_count >= BEER_REG_MAX_VALUES) return 8;            /* ERROR_NOT_ENOUGH_MEMORY */
        v = &g_reg_values[g_reg_value_count];
        memset(v, 0, sizeof(*v));
        v->path = strdup(path); v->name = strdup(lname);
        if (!v->path || !v->name) { free((void *)v->path); free((void *)v->name); memset(v, 0, sizeof(*v)); return 8; }
        ++g_reg_value_count;
    }
    u8 *copy = malloc(size ? size : 1);
    if (!copy) return 8;
    if (size) memcpy(copy, data, size);
    free(v->blob);
    v->blob = copy; v->blob_size = size; v->type = type;
    return 0;
}
static u64 reg_create(u64 key, const char *subkey, u64 *result, u32 *disposition)
{
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    char path[192];
    u64 status = 6;
    if (reg_key_path(key, path, sizeof(path))) {
        if (subkey) reg_append_path(path, sizeof(path), subkey);
        reg_seed_java_for_path_locked(path);
        const int existed = reg_key_exists_locked(path);
        status = 0;
        if (!existed) status = reg_set_locked(path, "\x01key", 0, NULL, 0);          /* marker value */
        if (!status) {
            if (disposition) *disposition = existed ? 2u : 1u;                      /* OPENED_EXISTING / CREATED_NEW */
            status = 5;
            for (int i = 0; i < BEER_REG_MAX_HANDLES; ++i)
                if (!g_reg_open_paths[i][0]) {
                    snprintf(g_reg_open_paths[i], sizeof(g_reg_open_paths[i]), "%s", path);
                    if (result) *result = BEER_REG_HANDLE_BASE + 4u * (u64)i;
                    status = 0;
                    break;
                }
            if (status) status = 8;
        }
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}
static void reg_to_utf16(const char *in, u32 bytes, u16 *out)
{
    for (u32 i = 0; i < bytes; ++i) out[i] = (unsigned char)in[i];
}
static u64 reg_set_value(u64 key, const char *name, u32 type, const void *data, u32 size, int wide)
{
    if (!data && size) return 87;
    char path[192], lname[96];
    reg_lower_name(name ? name : "", lname, sizeof(lname));
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    u64 status = 6;
    if (reg_key_path(key, path, sizeof(path)) && reg_key_exists_locked(path)) {
        const int text = type == 1 || type == 2 || type == 7;
        if (text && !wide) {                                    /* stored as UTF-16 */
            u16 *tmp = malloc(((size_t)size + 1) * 2);
            if (!tmp) { pthread_mutex_unlock(&g_reg_mutex); return 8; }
            reg_to_utf16(data, size, tmp);
            status = reg_set_locked(path, lname, type, tmp, size * 2);
            free(tmp);
        } else status = reg_set_locked(path, lname, type, data, size);
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}
static u64 __attribute__((ms_abi))
impl_RegCreateKeyExW(u64 key, const u16 *sub, u32 reserved, const u16 *cls, u32 options, u32 sam, void *sa,
                     u64 *result, u32 *disposition)
{
    (void)reserved; (void)cls; (void)options; (void)sam; (void)sa;
    char narrow[192];
    reg_narrow(sub, narrow, sizeof(narrow));
    return reg_create(key, narrow, result, disposition);
}
static u64 __attribute__((ms_abi))
impl_RegCreateKeyExA(u64 key, const char *sub, u32 reserved, const char *cls, u32 options, u32 sam, void *sa,
                     u64 *result, u32 *disposition)
{
    (void)reserved; (void)cls; (void)options; (void)sam; (void)sa;
    return reg_create(key, sub, result, disposition);
}
static u64 __attribute__((ms_abi))
impl_RegSetValueExW(u64 key, const u16 *name, u32 reserved, u32 type, const u8 *data, u32 size)
{
    (void)reserved;
    char narrow[96];
    reg_narrow(name, narrow, sizeof(narrow));
    return reg_set_value(key, narrow, type, data, size, 1);
}
static u64 __attribute__((ms_abi))
impl_RegSetValueExA(u64 key, const char *name, u32 reserved, u32 type, const u8 *data, u32 size)
{
    (void)reserved;
    return reg_set_value(key, name, type, data, size, 0);
}
static u64 reg_delete_value(u64 key, const char *name)
{
    char path[192], lname[96];
    reg_lower_name(name ? name : "", lname, sizeof(lname));
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    u64 status = 6;
    if (reg_key_path(key, path, sizeof(path))) {
        BeerRegValue *v = reg_find_locked(path, lname);
        status = 2;
        if (v && !BEER_REG_HIDDEN(v)) { reg_remove_value_locked(v); status = 0; }
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}
static u64 __attribute__((ms_abi)) impl_RegDeleteValueW(u64 key, const u16 *name)
{
    char narrow[96];
    reg_narrow(name, narrow, sizeof(narrow));
    return reg_delete_value(key, narrow);
}
static u64 __attribute__((ms_abi)) impl_RegDeleteValueA(u64 key, const char *name) { return reg_delete_value(key, name); }
/* RegDeleteKey: the key and everything below it (Windows requires no subkeys for RegDeleteKey, but installers
 * only delete what they created, and RegDeleteTree callers expect the subtree to go). */
static u64 reg_delete_key(u64 key, const char *subkey)
{
    char path[192];
    pthread_mutex_lock(&g_reg_mutex);
    reg_seed_locked();
    u64 status = 6;
    if (reg_key_path(key, path, sizeof(path))) {
        if (subkey) reg_append_path(path, sizeof(path), subkey);
        status = 2;
        const size_t n = strlen(path);
        for (int k = 0; k < g_reg_value_count;) {
            const char *p = g_reg_values[k].path;
            if (!strncmp(p, path, n) && (p[n] == 0 || p[n] == '\\')) {
                if (!g_reg_values[k].blob) { ++k; status = 5; continue; }      /* seeded system keys are protected */
                reg_remove_value_locked(&g_reg_values[k]);
                if (status == 2) status = 0;
            } else ++k;
        }
    }
    pthread_mutex_unlock(&g_reg_mutex);
    return status;
}
static u64 __attribute__((ms_abi)) impl_RegDeleteKeyW(u64 key, const u16 *sub)
{
    char narrow[192];
    reg_narrow(sub, narrow, sizeof(narrow));
    return reg_delete_key(key, narrow);
}
static u64 __attribute__((ms_abi)) impl_RegDeleteKeyA(u64 key, const char *sub) { return reg_delete_key(key, sub); }
static u64 __attribute__((ms_abi)) impl_RegDeleteKeyExW(u64 key, const u16 *sub, u32 sam, u32 reserved)
    { (void)sam; (void)reserved; return impl_RegDeleteKeyW(key, sub); }
static u64 __attribute__((ms_abi)) impl_RegDeleteKeyExA(u64 key, const char *sub, u32 sam, u32 reserved)
    { (void)sam; (void)reserved; return impl_RegDeleteKeyA(key, sub); }
