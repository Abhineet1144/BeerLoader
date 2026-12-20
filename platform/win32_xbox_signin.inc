/* ---- BEER_XBOX_SIGNIN=1: Beer as the platform shell for Xbox sign-in (GDK "platform remote connect") ----
 * With Gaming Services' user service running in the game process (BEER_GDK_LOCAL_SERVICES=1), Microsoft's XAL inside
 * xgameruntime.dll signs the player in with the Microsoft account device flow: it asks login.live.com for a one-time
 * code and polls until the player has entered it at the verification page. Showing that code is the platform's job;
 * the runtime raises it through the handlers registered with XUserPlatformRemoteConnectSetEventHandlers (users
 * provider slot 43; slot 44 is XUserPlatformRemoteConnectCancelPrompt). Nothing else displays it on this path, so
 * Beer registers those handlers itself, once, when the game first obtains the users provider, and shows the prompt:
 * a desktop notification, the log, and the verification page opened in the browser. The account, its tokens and the
 * sign-in itself stay Microsoft's (XAL talks to Xbox Live through WinHTTP; tokens are kept by the Credential
 * Manager in the prefix). Off unless the switch is set. */

static const u8 g_xbox_users_provider[16] = { 0x77,0xd1,0xac,0x01, 0xf9,0x91, 0x63,0x47, 0xa3,0x8e,0xcc,0xbb,0x55,0xce,0x32,0xe0 };
#define XBOX_SLOT_REMOTE_CONNECT_SET_HANDLERS 43

static int xbox_signin_enabled(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_XBOX_SIGNIN") && !strcmp(getenv("BEER_XBOX_SIGNIN"), "1");
    return on;
}

/* Copies a NUL-terminated guest string if the pointer is readable; "" otherwise (the handler arguments are checked
 * before use: a wrong guess about their order must not crash the game). */
static void xbox_read_string(u64 address, char *out, size_t cap)
{
    out[0] = 0;
    if (!address || address < 0x10000 || cap < 2) return;
    struct iovec local = { out, cap - 1 }, remote = { (void *)(uintptr_t)address, cap - 1 };
    ssize_t got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (got <= 0) {                     /* the tail may cross into an unmapped page: retry up to the page end */
        const size_t to_page_end = 4096 - (size_t)(address & 4095);
        local.iov_len = remote.iov_len = to_page_end < cap - 1 ? to_page_end : cap - 1;
        got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    }
    if (got <= 0) { out[0] = 0; return; }
    out[got] = 0;
    for (ssize_t i = 0; i < got; ++i)
        if (!out[i]) return;
        else if ((u8)out[i] < 32 || (u8)out[i] > 126) { out[0] = 0; return; }
    out[got] = 0;
}

static void xbox_spawn(char *const argv[])
{
    pid_t child;
    if (posix_spawnp(&child, argv[0], NULL, NULL, argv, environ) == 0) {
        /* reaped by the SIGCHLD handling of the loader, or left to init when the game exits */
    }
}

/* ShowPrompt(context, userIdentifier, operation, url, code, qrCodeSize, qrCode). The url and code are found among
 * the arguments by content (an http(s) URL; a short code), and logged raw the first time for verification. */
static void __attribute__((ms_abi))
xbox_remote_connect_show(u64 context, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)context;
    const u64 args[6] = { a1, a2, a3, a4, a5, a6 };
    char url[512] = "", code[64] = "", text[512];
    for (int i = 0; i < 6; ++i) {
        if (args[i] < 0x10000) continue;
        xbox_read_string(args[i], text, sizeof(text));
        if (!url[0] && (!strncmp(text, "https://", 8) || !strncmp(text, "http://", 7))) snprintf(url, sizeof(url), "%s", text);
        else if (!code[0] && text[0] && strlen(text) <= 32 && !strchr(text, ' ') && strncmp(text, "http", 4))
            snprintf(code, sizeof(code), "%s", text);
    }
    static _Atomic(int) logged_raw;
    if (!atomic_exchange(&logged_raw, 1))
        fprintf(stderr, "[XBOX] remote-connect ShowPrompt args: %llx %llx %llx %llx %llx %llx\n", (unsigned long long)a1,
                (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)a4, (unsigned long long)a5,
                (unsigned long long)a6);
    if (!url[0] || !code[0]) {
        fprintf(stderr, "[XBOX] sign-in prompt: could not read the link/code from the arguments\n");
        return;
    }
    fprintf(stderr, "[XBOX] Sign in to Xbox: open %s and enter the code %s\n", url, code);
    char body[256];
    snprintf(body, sizeof(body), "Open %s and enter the code:  %s", url, code);
    char *notify[] = { (char *)"notify-send", (char *)"--app-name=Beer", (char *)"--expire-time=0",
                       (char *)"Xbox sign-in", body, NULL };
    xbox_spawn(notify);
    const char *open_browser = getenv("BEER_XBOX_SIGNIN_BROWSER");
    if (!open_browser || strcmp(open_browser, "0")) {
        char link[640];
        snprintf(link, sizeof(link), "%s%sotc=%s", url, strchr(url, '?') ? "&" : "?", code);
        char *open[] = { (char *)"xdg-open", link, NULL };
        xbox_spawn(open);
    }
}

static void __attribute__((ms_abi)) xbox_remote_connect_close(u64 context, u64 user, u64 operation)
{
    (void)context; (void)user; (void)operation;
    fprintf(stderr, "[XBOX] sign-in prompt closed by the runtime\n");
    char *notify[] = { (char *)"notify-send", (char *)"--app-name=Beer", (char *)"Xbox sign-in",
                       (char *)"The sign-in prompt was closed.", NULL };
    xbox_spawn(notify);
}

/* XUserPlatformRemoteConnectEventHandlers { show, close, context }: kept for the life of the process. */
static u64 g_xbox_remote_connect_handlers[3];

/* Called with every object QueryApiImpl hands out; registers the handlers on the first users provider. */
static void beer_xbox_signin_provider(const u8 *provider, u64 object)
{
    static _Atomic(int) registered;
    if (!xbox_signin_enabled() || !provider || !object || memcmp(provider, g_xbox_users_provider, 16)) return;
    if (atomic_exchange(&registered, 1)) return;
    g_xbox_remote_connect_handlers[0] = (u64)(uintptr_t)xbox_remote_connect_show;
    g_xbox_remote_connect_handlers[1] = (u64)(uintptr_t)xbox_remote_connect_close;
    g_xbox_remote_connect_handlers[2] = 0;
    const u64 fn = (*(const u64 **)(uintptr_t)object)[XBOX_SLOT_REMOTE_CONNECT_SET_HANDLERS];
    const u64 hr = call_guest_nested((GuestNtCall)(uintptr_t)fn, object, 0 /* default task queue */,
                                     (u64)(uintptr_t)g_xbox_remote_connect_handlers, 0, 0, 0, 0, 0, 0, 0, 0);
    fprintf(stderr, "[XBOX] registered as the platform sign-in prompt (XUserPlatformRemoteConnectSetEventHandlers) -> 0x%llx\n",
            (unsigned long long)hr);
}
