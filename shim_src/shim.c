/*
 * s3_shim — proxy d3d8.dll for Castle of Shikigami 3 (Taito Type X) on a normal PC.
 *
 * - Replaces the JVS I/O board on COM2 with an emulated one driven by
 *   XInput pads, generic USB (WinMM joystick) pads and the keyboard.
 * - Redirects the hard-coded d:\SHI3.dat, s3stg.dat, s3rnk.dat files into <game dir>\save\.
 * - Optional windowed mode (hooks IDirect3D8::CreateDevice / Reset).
 *
 * Works by patching game.exe's import table at load time; game.exe itself is not modified.
 * Settings: s3_shim.ini next to game.exe (written with defaults on first run).
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <d3d8.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

/* ================================================================== */
/* config / log                                                        */
/* ================================================================== */
static char g_dir[MAX_PATH];      /* game dir, with trailing '\' */
static char g_ini[MAX_PATH];
static char g_savedir[MAX_PATH];  /* with trailing '\' */
static FILE *g_log;
static char g_logpath[MAX_PATH];   /* s3_shim.log */
static int  g_logjvs;
static int  g_crashlog;            /* [Debug] CrashLog: log crashes (and write s3_crash.dmp) */
static int  g_windowed;
static int  g_exclusive;          /* [Video] Exclusive: with Windowed=0, real exclusive fullscreen whatever KeepAspect and Rotation say */
static int  g_winscale;
static int  g_sync;               /* [Video] SyncFrames: wait for the GPU after each Present */
static int  g_bufs = 1;           /* [Video] BackBuffers: most back buffers the game may use, 0 = leave its choice */
static int  g_rot;                /* [Video] Rotation: 0 = off, 90, 180 or 270 */
static int  g_keep = 1;           /* [Video] KeepAspect: with Windowed=0, a borderless window over the monitor and a picture that keeps its shape */
static int  g_pipe;               /* Present is replaced by a software blit that turns and/or fits the frame: Rotation, or fullscreen with KeepAspect */
static int  g_scan, g_scan_str = 40, g_scan_gap = 2, g_scan_thick = 1, g_scan_vert;   /* [Video] scanline overlay */
static UINT g_adapter;            /* D3D8 adapter (monitor) to use, 0 = primary */
static CRITICAL_SECTION g_logcs;

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    EnterCriticalSection(&g_logcs);
    va_list ap; va_start(ap, fmt);
    vfprintf(g_log, fmt, ap); va_end(ap);
    fflush(g_log);
    LeaveCriticalSection(&g_logcs);
}

static int ini_int(const char *sec, const char *key, int def)
{
    return (int)GetPrivateProfileIntA(sec, key, def, g_ini);
}


/* ================================================================== */
/* crash log: where the game (or the shim) died, in s3_shim.log      */
/* ================================================================== */
typedef struct { DWORD tid; EXCEPTION_POINTERS *ep; BOOL client; } S3_MDEI;
typedef BOOL (WINAPI *PFN_MDWD)(HANDLE, DWORD, HANDLE, DWORD, const void *, const void *, const void *);

static void crash_where(const void *addr, char *out, size_t cap)
{
    HMODULE m = NULL;
    out[0] = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m) && m) {
        char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof path);
        const char *base = strrchr(path, '\\'); base = base ? base + 1 : path;
        snprintf(out, cap, "%s+%lX", base, (unsigned long)((const char *)addr - (const char *)m));
    }
}

static void crash_write_dump(EXCEPTION_POINTERS *ep)
{
    HMODULE dbg = LoadLibraryA("dbghelp.dll");
    PFN_MDWD wr = dbg ? (PFN_MDWD)GetProcAddress(dbg, "MiniDumpWriteDump") : NULL;
    if (!wr) return;
    char path[MAX_PATH]; snprintf(path, sizeof path, "%ss3_crash.dmp", g_dir);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    S3_MDEI ei = { GetCurrentThreadId(), ep, FALSE };
    wr(GetCurrentProcess(), GetCurrentProcessId(), f, 0x40 | 0x1000, &ei, NULL, NULL);   /* normal + indirectly referenced memory + thread info */
    CloseHandle(f);
    logf_("crash dump written: %s\n", path);
}

static LONG crash_report(EXCEPTION_POINTERS *ep, const char *tag)
{
    static int total;
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    const CONTEXT *c = ep->ContextRecord;
    const DWORD code = er->ExceptionCode;
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_IN_PAGE_ERROR: case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION: case EXCEPTION_INT_DIVIDE_BY_ZERO: case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_STACK_OVERFLOW: case EXCEPTION_DATATYPE_MISALIGNMENT: case 0xC0000374: case 0xC0000409: break;
    default: return EXCEPTION_CONTINUE_SEARCH;
    }
    if (total >= 500) return EXCEPTION_CONTINUE_SEARCH;
    if (tag[0] == 'E') {   /* first chance: the game may handle these itself, so log a given address only a few times */
        static const void *seen[64]; static int cnt[64]; int k = 0;
        while (k < 63 && seen[k] && seen[k] != er->ExceptionAddress) k++;
        if (!seen[k]) seen[k] = er->ExceptionAddress;
        if (cnt[k]++ >= 3) return EXCEPTION_CONTINUE_SEARCH;
    }
    total++;
    char where[MAX_PATH + 24];
    crash_where(er->ExceptionAddress, where, sizeof where);
    logf_("%s code=%08lX at %p (%s) tick=%lu", tag, (unsigned long)code, er->ExceptionAddress, where, (unsigned long)GetTickCount());
    if (code == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        logf_(" %s of %p", er->ExceptionInformation[0] ? "write" : "read", (void *)er->ExceptionInformation[1]);
    logf_("\n  eax=%08lX ecx=%08lX edx=%08lX ebx=%08lX esp=%08lX ebp=%08lX esi=%08lX edi=%08lX\n",
          c->Eax, c->Ecx, c->Edx, c->Ebx, c->Esp, c->Ebp, c->Esi, c->Edi);
    logf_("  stack addresses inside modules:");
    const unsigned *sp = (const unsigned *)c->Esp;
    int shown = 0;
    for (int i = 0; i < 128 && shown < 24 && !IsBadReadPtr(sp + i, 4); i++) {
        char w[MAX_PATH + 24];
        crash_where((const void *)(uintptr_t)sp[i], w, sizeof w);
        if (w[0] && sp[i] > 0x10000) { logf_(" %s", w); shown++; }
    }
    logf_("\n");
    if (!IsBadReadPtr(er->ExceptionAddress, 16)) {
        const unsigned char *p = (const unsigned char *)er->ExceptionAddress;
        logf_("  code bytes:");
        for (int i = 0; i < 16; i++) logf_(" %02X", p[i]);
        logf_("\n");
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG CALLBACK crash_veh(EXCEPTION_POINTERS *ep) { return crash_report(ep, "EXC"); }
static LONG WINAPI crash_uef(EXCEPTION_POINTERS *ep)
{
    if (!g_log) g_log = fopen(g_logpath, "w");   /* [Debug] Log=0: a real crash still leaves the log file */
    crash_report(ep, "UNHANDLED");
    logf_("unhandled exception: the process is going down\n");
    crash_write_dump(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

static const char DEFAULT_INI[] =
"; s3_shim settings. Delete this file to restore defaults.\r\n"
"[Video]\r\n"
"; Windowed is on/off (0 or 1): 1 = window, 0 = fullscreen (see KeepAspect)\r\n"
"Windowed=0\r\n"
"\r\n"
"; KeepAspect is on/off (0 or 1) and only matters when Windowed=0. 1 (default) = fullscreen is a borderless window\r\n"
"; over the monitor and the picture keeps its shape, with black bars at the sides or at the top and bottom.\r\n"
"; 0 = the original exclusive fullscreen, where the monitor or the driver stretches the picture to fill the screen.\r\n"
"KeepAspect=0\r\n"
"\r\n"
"; Exclusive is on/off (0 or 1) and only matters when Windowed=0. 1 = the game's own exclusive fullscreen: the display is\r\n"
"; switched to 640x480, and KeepAspect and Rotation are ignored. 0 = KeepAspect and Rotation decide.\r\n"
"Exclusive=1\r\n"
"\r\n"
"; window size multiplier for windowed mode\r\n"
"WindowScale=1\r\n"
"\r\n"
"; which monitor to use, fullscreen or windowed: 1 = primary, 2 = the next one, ...\r\n"
"; (numbered in Direct3D adapter order; the monitors found are listed in s3_shim.log when Log=1)\r\n"
"Monitor=2\r\n"
"\r\n"
"; Input lag: BackBuffers (a number, not on/off) = the most back buffers the game may use (1 = no extra frame queued; 0 = leave\r\n"
"; the game's own choice).\r\n"
"BackBuffers=1\r\n"
"\r\n"
"; Input lag: SyncFrames is on/off (0 or 1; any other number counts as 1): 1 (default) waits for the GPU after every frame so the driver cannot queue\r\n"
"; frames ahead (lower lag, a little more CPU use).\r\n"
"SyncFrames=1\r\n"
"\r\n"
"; FrameRate (a number, 0 = no limit): the game runs one frame per screen refresh, so on a 120, 144 or 240 Hz monitor it would be\r\n"
"; far too fast. The shim holds it to this many frames a second. The arcade runs at 60.\r\n"
"FrameRate=60\r\n"
"\r\n"
"; Rotation: 0 = off, 90 = turn the picture a quarter turn counter-clockwise (the game draws its\r\n"
"; vertical picture on its side, so 90 stands it upright on a normal landscape screen), 270 = the\r\n"
"; other way, 180 = upside down. The window follows the turned picture. With Windowed=0 and\r\n"
"; rotation on you get a borderless window covering the monitor, the picture centred in it.\r\n"
"Rotation=0\r\n"
"\r\n"
"; scanlines on/off (0 or 1): dark lines drawn over the picture just before it is shown\r\n"
"Scanlines=1\r\n"
"\r\n"
"; how dark the lines are, 0-100\r\n"
"ScanlineStrength=50\r\n"
"\r\n"
"; one line every this many pixels (2 or more) of the picture drawn on: the game's 640x480 frame, or the output with rotation\r\n"
"ScanlineSpacing=2\r\n"
"\r\n"
"; how many pixels thick each dark line is (1 up to ScanlineSpacing minus 1)\r\n"
"ScanlineThickness=1\r\n"
"\r\n"
"; ScanlineDirection is 0 or 1: 0 = lines run along the rows of what is drawn on, 1 = along its columns\r\n"
"ScanlineDirection=0\r\n"
"\r\n"
"[Pad]\r\n"
"; XInput (Xbox-style) pads, player 1 = first pad, player 2 = second.\r\n"
"; Values: A B X Y LB RB LT RT BACK START LS RS (empty = unused)\r\n"
"Button1=X\r\n"
"Button2=RB\r\n"
"Button3=Y\r\n"
"Button4=A\r\n"
"Start=START\r\n"
"Coin=LT\r\n"
"Service=RS\r\n"
"Test=LS\r\n"
"\r\n"
"; left stick dead zone, 0-32767 (d-pad always works)\r\n"
"DeadZone=12000\r\n"
"\r\n"
"[Joystick]\r\n"
"; generic USB pads (DirectInput/WinMM). Button numbers start at 1, 0 = unused.\r\n"
"; Enabled is on/off (0 or 1): set it to 0 if an Xbox pad gets double input.\r\n"
"Enabled=0\r\n"
"Button1=1\r\n"
"Button2=2\r\n"
"Button3=3\r\n"
"Button4=4\r\n"
"Start=10\r\n"
"Coin=9\r\n"
"Service=0\r\n"
"Test=0\r\n"
"\r\n"
"[Keyboard]\r\n"
"; player 1, virtual-key codes in hex. Default: arrows, Z X C V = buttons 1-4, 1 = start, 5 = coin,\r\n"
"; F1 = service, F2 = test menu\r\n"
"Up=26\r\nDown=28\r\nLeft=25\r\nRight=27\r\n"
"Button1=5A\r\nButton2=58\r\nButton3=43\r\nButton4=56\r\n"
"Start=31\r\nCoin=35\r\n"
"Service=70\r\nTest=71\r\n"
"\r\n"
"[Debug]\r\n"
"; Log is on/off (0 or 1): 1 = write s3_shim.log, 0 (default) = no log file (a crash still writes the log and s3_crash.dmp)\r\n"
"Log=0\r\n"
"\r\n"
"; LogJVS is on/off (0 or 1): 1 = log every JVS packet to s3_shim.log\r\n"
"LogJVS=0\r\n"
"\r\n"
"; CrashLog is on/off (0 or 1): 1 = log crashes (fault address, registers, call addresses) to s3_shim.log and write s3_crash.dmp\r\n"
"CrashLog=1\r\n"
"";


/* ================================================================== */
/* input                                                               */
/* ================================================================== */
enum { IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT, IN_B1, IN_B2, IN_B3, IN_B4,
       IN_START, IN_COIN, IN_SERVICE, IN_TEST, IN_COUNT };
static const char *IN_NAMES[IN_COUNT] = { "Up","Down","Left","Right","Button1","Button2",
    "Button3","Button4","Start","Coin","Service","Test" };

typedef struct { WORD wButtons; BYTE bLT, bRT; SHORT sLX, sLY, sRX, sRY; } XPAD;
typedef struct { DWORD dwPacket; XPAD pad; } XSTATE;
typedef DWORD (WINAPI *XInputGetState_t)(DWORD, XSTATE *);
static XInputGetState_t pXInputGetState;

#define XB_UP    0x0001
#define XB_DOWN  0x0002
#define XB_LEFT  0x0004
#define XB_RIGHT 0x0008
#define XB_START 0x0010
#define XB_BACK  0x0020
#define XB_LS    0x0040
#define XB_RS    0x0080
#define XB_LB    0x0100
#define XB_RB    0x0200
#define XB_A     0x1000
#define XB_B     0x2000
#define XB_X     0x4000
#define XB_Y     0x8000
#define XB_LT    0x10000   /* pseudo bits for triggers */
#define XB_RT    0x20000

static DWORD g_xmap[IN_COUNT];     /* XInput mask per input */
static int   g_jmap[IN_COUNT];     /* WinMM button number (1-based) */
static int   g_kmap[IN_COUNT];     /* virtual key, player 1 only */
static int   g_dead;
static int   g_joyon;
static UINT  g_joyid[2] = { (UINT)-1, (UINT)-1 };
static DWORD g_joyscan;
static DWORD g_gamepid;

static DWORD xname(const char *s)
{
    static const struct { const char *n; DWORD m; } t[] = {
        {"A",XB_A},{"B",XB_B},{"X",XB_X},{"Y",XB_Y},{"LB",XB_LB},{"RB",XB_RB},
        {"LT",XB_LT},{"RT",XB_RT},{"BACK",XB_BACK},{"START",XB_START},{"LS",XB_LS},{"RS",XB_RS} };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!lstrcmpiA(s, t[i].n)) return t[i].m;
    return 0;
}

static void ini_value(const char *sec, int in, const char *def, char *buf, DWORD n)
{
    GetPrivateProfileStringA(sec, IN_NAMES[in], def, buf, n, g_ini);
}

static void load_input_config(void)
{
    char buf[32];
    for (int i = IN_B1; i < IN_COUNT; i++) {
        ini_value("Pad", i, "", buf, sizeof buf);
        g_xmap[i] = xname(buf);
        ini_value("Joystick", i, "0", buf, sizeof buf);
        g_jmap[i] = atoi(buf);
    }
    for (int i = 0; i < IN_COUNT; i++) {
        ini_value("Keyboard", i, "0", buf, sizeof buf);
        g_kmap[i] = (int)strtol(buf, NULL, 16);
    }
    g_dead  = ini_int("Pad", "DeadZone", 12000);
    g_joyon = ini_int("Joystick", "Enabled", 1);

    HMODULE x = LoadLibraryA("xinput1_4.dll");
    if (!x) x = LoadLibraryA("xinput1_3.dll");
    if (!x) x = LoadLibraryA("xinput9_1_0.dll");
    if (x) pXInputGetState = (XInputGetState_t)GetProcAddress(x, "XInputGetState");
    logf_("xinput: %s\n", pXInputGetState ? "available" : "not available");
}

static void scan_joysticks(void)
{
    UINT n = joyGetNumDevs(), found = 0;
    g_joyid[0] = g_joyid[1] = (UINT)-1;
    for (UINT id = 0; id < n && found < 2; id++) {
        JOYINFOEX ji; memset(&ji, 0, sizeof ji);
        ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(id, &ji) == JOYERR_NOERROR) g_joyid[found++] = id;
    }
}

static int game_has_focus(void)
{
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == g_gamepid;
}

/* player 0/1 -> bitmask of (1 << IN_*) */
static unsigned read_player(int p)
{
    unsigned m = 0;

    if (pXInputGetState) {
        XSTATE st;
        if (pXInputGetState((DWORD)p, &st) == 0) {
            DWORD b = st.pad.wButtons;
            if (st.pad.bLT > 100) b |= XB_LT;
            if (st.pad.bRT > 100) b |= XB_RT;
            if ((b & XB_UP)    || st.pad.sLY >  g_dead) m |= 1u << IN_UP;
            if ((b & XB_DOWN)  || st.pad.sLY < -g_dead) m |= 1u << IN_DOWN;
            if ((b & XB_LEFT)  || st.pad.sLX < -g_dead) m |= 1u << IN_LEFT;
            if ((b & XB_RIGHT) || st.pad.sLX >  g_dead) m |= 1u << IN_RIGHT;
            for (int i = IN_B1; i < IN_COUNT; i++)
                if (g_xmap[i] && (b & g_xmap[i])) m |= 1u << i;
        }
    }

    if (g_joyon && g_joyid[p] != (UINT)-1) {
        JOYINFOEX ji; memset(&ji, 0, sizeof ji);
        ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(g_joyid[p], &ji) == JOYERR_NOERROR) {
            /* axes are 0..65535, centre 32767 */
            if (ji.dwYpos < 16384) m |= 1u << IN_UP;
            if (ji.dwYpos > 49151) m |= 1u << IN_DOWN;
            if (ji.dwXpos < 16384) m |= 1u << IN_LEFT;
            if (ji.dwXpos > 49151) m |= 1u << IN_RIGHT;
            if (ji.dwPOV != JOY_POVCENTERED && ji.dwPOV <= 36000) {
                DWORD a = ji.dwPOV;
                if (a >= 31500 || a <= 4500)  m |= 1u << IN_UP;
                if (a >= 4500  && a <= 13500) m |= 1u << IN_RIGHT;
                if (a >= 13500 && a <= 22500) m |= 1u << IN_DOWN;
                if (a >= 22500 && a <= 31500) m |= 1u << IN_LEFT;
            }
            for (int i = IN_B1; i < IN_COUNT; i++)
                if (g_jmap[i] > 0 && g_jmap[i] <= 32 && (ji.dwButtons & (1u << (g_jmap[i] - 1))))
                    m |= 1u << i;
        }
    }

    if (p == 0 && game_has_focus()) {
        for (int i = 0; i < IN_COUNT; i++)
            if (g_kmap[i] && (GetAsyncKeyState(g_kmap[i]) & 0x8000)) m |= 1u << i;
    }
    return m;
}

/* ================================================================== */
/* JVS I/O board emulation                                             */
/* ================================================================== */
#define FAKE_COM ((HANDLE)(ULONG_PTR)0x4A565331)   /* "JVS1" */

static CRITICAL_SECTION g_jvscs;
static BYTE  g_addr;              /* 0 = not addressed */
static BYTE  g_rx[1024];          /* bytes waiting for the game to read */
static int   g_rxlen, g_rxpos;
static BYTE  g_last[512];         /* last reply, for 2F retransmit */
static int   g_lastlen;
static int   g_coins[2];
static int   g_coinprev[2];

static const char JVS_ID[] = "SEGA ENTERPRISES,LTD.;I/O BD JVS;837-13551;Ver1.00";

static void dump(const char *tag, const BYTE *b, int n)
{
    if (!g_logjvs) return;
    char line[1600]; int o = 0;
    for (int i = 0; i < n && o < (int)sizeof line - 4; i++) o += sprintf(line + o, "%02X ", b[i]);
    line[o] = 0;
    logf_("%s %s\n", tag, line);
}

/* append one raw byte to the reply, escaping E0/D0 */
static void put_esc(BYTE *out, int *n, BYTE v)
{
    if (v == 0xE0 || v == 0xD0) { out[(*n)++] = 0xD0; out[(*n)++] = (BYTE)(v - 1); }
    else out[(*n)++] = v;
}

static void send_reply(const BYTE *payload, int plen)   /* payload = status + reports */
{
    BYTE out[600]; int n = 0;
    BYTE sum = 0;
    out[n++] = 0xE0;
    put_esc(out, &n, 0x00);                 sum += 0x00;
    put_esc(out, &n, (BYTE)(plen + 1));     sum += (BYTE)(plen + 1);
    for (int i = 0; i < plen; i++) { put_esc(out, &n, payload[i]); sum += payload[i]; }
    put_esc(out, &n, sum);

    memcpy(g_last, out, n); g_lastlen = n;
    if (g_rxlen + n <= (int)sizeof g_rx) { memcpy(g_rx + g_rxlen, out, n); g_rxlen += n; }
    dump("<<", out, n);
}

static void poll_coins(unsigned p0, unsigned p1)
{
    unsigned c[2] = { p0 & (1u << IN_COIN), p1 & (1u << IN_COIN) };
    for (int i = 0; i < 2; i++) {
        if (c[i] && !g_coinprev[i] && g_coins[i] < 0x3FFF) g_coins[i]++;
        g_coinprev[i] = c[i] != 0;
    }
}

/* JVS player byte layout (standard):
 *  byte0: 7 start, 6 service, 5 up, 4 down, 3 left, 2 right, 1 push1, 0 push2
 *  byte1: 7 push3, 6 push4, 5 push5, 4 push6, ...
 * system byte: 7 test */
static void player_bytes(unsigned m, BYTE *b0, BYTE *b1)
{
    BYTE a = 0, b = 0;
    if (m & (1u << IN_START))   a |= 0x80;
    if (m & (1u << IN_SERVICE)) a |= 0x40;
    if (m & (1u << IN_UP))      a |= 0x20;
    if (m & (1u << IN_DOWN))    a |= 0x10;
    if (m & (1u << IN_LEFT))    a |= 0x08;
    if (m & (1u << IN_RIGHT))   a |= 0x04;
    if (m & (1u << IN_B1))      a |= 0x02;   /* push 1 */
    if (m & (1u << IN_B2))      a |= 0x01;   /* push 2 */
    if (m & (1u << IN_B3))      b |= 0x80;   /* push 3 */
    if (m & (1u << IN_B4))      b |= 0x40;   /* push 4 */
    *b0 = a; *b1 = b;
}

/* handle one complete, unescaped request: node, len, data[len-1] (checksum already verified) */
static void jvs_request(BYTE node, const BYTE *d, int n)
{
    BYTE rep[512]; int r = 0;
    int i = 0;

    /* Node 0: Type X-specific commands to the board itself (not standard JVS).
     * game.exe 0x51f8c0 expects a bare report 01 for 04 and 05 (05 takes 2 bytes,
     * e.g. 05 03 E8). Without a reply the game shows "I/O ERROR". */
    if (node == 0x00) {
        rep[r++] = 0x01;
        while (i < n) {
            BYTE cmd = d[i++];
            if (cmd == 0x05) i += 2;
            else if (cmd != 0x04) logf_("jvs: node 0 command %02X (unhandled args)\n", cmd);
            rep[r++] = 0x01;
            if (cmd != 0x04 && cmd != 0x05) break;
        }
        send_reply(rep, r);
        return;
    }

    if (node != 0xFF && (g_addr == 0 || node != g_addr)) return;   /* not for us */

    rep[r++] = 0x01;     /* status: normal */

    if (GetTickCount() - g_joyscan > 3000) { scan_joysticks(); g_joyscan = GetTickCount(); }
    unsigned p0 = read_player(0), p1 = read_player(1);
    poll_coins(p0, p1);

    while (i < n) {
        BYTE cmd = d[i++];
        switch (cmd) {
        case 0xF0:                               /* reset (arg D9) */
            i++;
            g_addr = 0;
            logf_("jvs: reset\n");
            return;                              /* no reply */
        case 0xF1:                               /* set address */
            g_addr = d[i++];
            logf_("jvs: address %d\n", g_addr);
            rep[r++] = 0x01;
            break;
        case 0xF2:                               /* comm method change */
            i++; rep[r++] = 0x01; break;
        case 0x10: {                             /* ID */
            rep[r++] = 0x01;
            memcpy(rep + r, JVS_ID, sizeof JVS_ID); r += sizeof JVS_ID;
            break; }
        case 0x11: rep[r++] = 0x01; rep[r++] = 0x13; break;   /* command rev 1.3 */
        case 0x12: rep[r++] = 0x01; rep[r++] = 0x30; break;   /* JVS rev 3.0 */
        case 0x13: rep[r++] = 0x01; rep[r++] = 0x10; break;   /* comm ver 1.0 */
        case 0x14: {                                          /* features */
            static const BYTE f[] = {
                0x01, 2, 13, 0,    /* switches: 2 players, 13 buttons */
                0x02, 2, 0, 0,     /* coins: 2 slots */
                0x03, 8, 10, 0,    /* analog: 8 ch, 10 bit */
                0x12, 6, 0, 0,     /* general-purpose outputs */
                0x00 };
            rep[r++] = 0x01;
            memcpy(rep + r, f, sizeof f); r += sizeof f;
            break; }
        case 0x15:                               /* main board ID string */
            while (i < n && d[i]) i++;
            i++;
            rep[r++] = 0x01;
            break;
        case 0x20: {                             /* switch inputs */
            int players = d[i++], bytes = d[i++];
            BYTE b0, b1;
            rep[r++] = 0x01;
            rep[r++] = ((p0 | p1) & (1u << IN_TEST)) ? 0x80 : 0x00;
            for (int p = 0; p < players; p++) {
                player_bytes(p == 0 ? p0 : (p == 1 ? p1 : 0), &b0, &b1);
                for (int k = 0; k < bytes; k++) rep[r++] = k == 0 ? b0 : (k == 1 ? b1 : 0);
            }
            break; }
        case 0x21: {                             /* coins */
            int slots = d[i++];
            rep[r++] = 0x01;
            for (int s = 0; s < slots; s++) {
                int c = s < 2 ? g_coins[s] : 0;
                rep[r++] = (BYTE)((c >> 8) & 0x3F);
                rep[r++] = (BYTE)(c & 0xFF);
            }
            break; }
        case 0x22: {                             /* analog */
            int ch = d[i++];
            rep[r++] = 0x01;
            for (int k = 0; k < ch; k++) { rep[r++] = 0x80; rep[r++] = 0x00; }
            break; }
        case 0x2F:                               /* retransmit last reply */
            if (g_lastlen && g_rxlen + g_lastlen <= (int)sizeof g_rx) {
                memcpy(g_rx + g_rxlen, g_last, g_lastlen); g_rxlen += g_lastlen;
            }
            return;
        case 0x30: {                             /* decrease coins */
            int s = d[i] - 1, amt = (d[i + 1] << 8) | d[i + 2];
            i += 3;
            if (s >= 0 && s < 2) { g_coins[s] -= amt; if (g_coins[s] < 0) g_coins[s] = 0; }
            rep[r++] = 0x01;
            break; }
        case 0x31: {                             /* increase coins */
            int s = d[i] - 1, amt = (d[i + 1] << 8) | d[i + 2];
            i += 3;
            if (s >= 0 && s < 2) g_coins[s] += amt;
            rep[r++] = 0x01;
            break; }
        case 0x32: {                             /* general-purpose output */
            int cnt = d[i++]; i += cnt;
            rep[r++] = 0x01;
            break; }
        case 0x37: i += 1; rep[r++] = 0x01; break;      /* GPO bit */
        case 0x38: i += 2; rep[r++] = 0x01; break;      /* GPO byte */
        default:
            logf_("jvs: unknown command %02X (node %02X) — stopping parse\n", cmd, node);
            rep[r++] = 0x02;                     /* report: parameter error */
            i = n;
            break;
        }
    }
    send_reply(rep, r);
}

/* game -> board: raw bytes as written to COM2 */
static void jvs_write(const BYTE *b, DWORD len)
{
    static BYTE pkt[600]; static int plen = 0, inpkt = 0, esc = 0;
    dump(">>", b, (int)len);
    for (DWORD k = 0; k < len; k++) {
        BYTE v = b[k];
        if (v == 0xE0) { inpkt = 1; plen = 0; esc = 0; continue; }
        if (!inpkt) continue;
        if (v == 0xD0) { esc = 1; continue; }
        if (esc) { v++; esc = 0; }
        if (plen < (int)sizeof pkt) pkt[plen++] = v;
        /* pkt: node, len, data..., sum   (len counts data + sum) */
        if (plen >= 2 && plen == pkt[1] + 2) {
            BYTE sum = 0;
            for (int i = 0; i < plen - 1; i++) sum += pkt[i];
            if (sum == pkt[plen - 1]) jvs_request(pkt[0], pkt + 2, pkt[1] - 1);
            else logf_("jvs: bad checksum\n");
            inpkt = 0;
        }
    }
}

/* ================================================================== */
/* kernel32 hooks                                                      */
/* ================================================================== */
static HANDLE (WINAPI *oCreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static BOOL   (WINAPI *oWriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL   (WINAPI *oReadFile)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL   (WINAPI *oCloseHandle)(HANDLE);
static HANDLE (WINAPI *oFindFirstFileA)(LPCSTR, LPWIN32_FIND_DATAA);
static UINT   (WINAPI *oGetDriveTypeA)(LPCSTR);
static IDirect3D8 *(WINAPI *oDirect3DCreate8)(UINT);

/* a file directly in the root of D: (the arcade's save drive), e.g. d:\SHI3.dat.
 * Deeper paths are left alone: the game folder itself may live on a D: drive. */
static int is_dpath(const char *p)
{
    return p && (p[0] == 'd' || p[0] == 'D') && p[1] == ':' && (p[2] == '\\' || p[2] == '/')
        && p[3] && !strpbrk(p + 3, "\\/");
}

static const char *redirect(const char *p, char *buf)
{
    if (!is_dpath(p)) return p;
    snprintf(buf, MAX_PATH, "%s%s", g_savedir, p + 3);
    return buf;
}

static int is_com2(const char *p)
{
    if (!p) return 0;
    const char *s = p;
    if (!strncmp(s, "\\\\.\\", 4)) s += 4;
    return !lstrcmpiA(s, "COM2");
}

static HANDLE WINAPI hCreateFileA(LPCSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                  DWORD disp, DWORD flags, HANDLE tmpl)
{
    if (is_com2(name)) {
        logf_("CreateFileA(%s) -> emulated JVS board\n", name);
        EnterCriticalSection(&g_jvscs);
        g_addr = 0; g_rxlen = g_rxpos = 0;
        LeaveCriticalSection(&g_jvscs);
        return FAKE_COM;
    }
    char buf[MAX_PATH];
    const char *p = redirect(name, buf);
    HANDLE h = oCreateFileA(p, acc, share, sa, disp, flags, tmpl);
    if (p != name || h == INVALID_HANDLE_VALUE)
        logf_("CreateFileA(%s%s%s) -> %s\n", name, p != name ? " => " : "", p != name ? p : "",
              h == INVALID_HANDLE_VALUE ? "FAILED" : "ok");
    return h;
}

static HANDLE WINAPI hFindFirstFileA(LPCSTR name, LPWIN32_FIND_DATAA fd)
{
    char buf[MAX_PATH];
    return oFindFirstFileA(redirect(name, buf), fd);
}

static UINT WINAPI hGetDriveTypeA(LPCSTR root)
{
    if (root && (root[0] == 'd' || root[0] == 'D') && root[1] == ':' &&
        (!root[2] || ((root[2] == '\\' || root[2] == '/') && !root[3])))
        return DRIVE_FIXED;
    return oGetDriveTypeA(root);
}

static BOOL WINAPI hWriteFile(HANDLE h, LPCVOID b, DWORD n, LPDWORD w, LPOVERLAPPED ov)
{
    if (h != FAKE_COM) return oWriteFile(h, b, n, w, ov);
    EnterCriticalSection(&g_jvscs);
    jvs_write((const BYTE *)b, n);
    LeaveCriticalSection(&g_jvscs);
    if (w) *w = n;
    return TRUE;
}

static BOOL WINAPI hReadFile(HANDLE h, LPVOID b, DWORD n, LPDWORD rd, LPOVERLAPPED ov)
{
    if (h != FAKE_COM) return oReadFile(h, b, n, rd, ov);
    EnterCriticalSection(&g_jvscs);
    int avail = g_rxlen - g_rxpos;
    int take = avail < (int)n ? avail : (int)n;
    if (take > 0) memcpy(b, g_rx + g_rxpos, take);
    g_rxpos += take;
    if (g_rxpos >= g_rxlen) g_rxpos = g_rxlen = 0;
    LeaveCriticalSection(&g_jvscs);
    if (take == 0) Sleep(2);     /* behave like a short serial timeout */
    if (rd) *rd = (DWORD)take;
    return TRUE;
}

static BOOL WINAPI hCloseHandle(HANDLE h)
{
    if (h == FAKE_COM) { logf_("JVS port closed\n"); return TRUE; }
    return oCloseHandle(h);
}

/* The game calls ChangeDisplaySettingsA itself. In a window or borderless fullscreen the desktop keeps its mode. */
static LONG WINAPI hChangeDisplaySettingsA(DEVMODEA *dm, DWORD fl)
{
    if (g_windowed || g_pipe) { logf_("ChangeDisplaySettingsA blocked\n"); return DISP_CHANGE_SUCCESSFUL; }
    return ChangeDisplaySettingsA(dm, fl);
}

/* EXIT(RESET) in the test menu: the game posts WM_CLOSE to its own window and exits. On the real machine that reboots
 * into the game again, so here it is started again on the way out. Esc and the window's close button do not go through
 * the game's PostMessageA, so they still quit. */
static BOOL (WINAPI *oPostMessageA)(HWND, UINT, WPARAM, LPARAM);
static VOID (WINAPI *oExitProcess)(UINT);
static volatile LONG g_restart;
static BOOL WINAPI hPostMessageA(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_CLOSE) { g_restart = 1; logf_("game requested close: will restart\n"); }
    return oPostMessageA(h, m, w, l);
}
static VOID WINAPI hExitProcess(UINT code)
{
    if (g_restart) {
        STARTUPINFOA si; PROCESS_INFORMATION pi;
        char exe[MAX_PATH];
        memset(&si, 0, sizeof si); si.cb = sizeof si;
        GetModuleFileNameA(NULL, exe, sizeof exe);
        AllowSetForegroundWindow((DWORD)-1);
        if (g_log) { fclose(g_log); g_log = NULL; }             /* the new copy writes the same log file */
        if (CreateProcessA(exe, GetCommandLineA(), NULL, NULL, FALSE, 0, NULL, g_dir, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
    }
    oExitProcess(code);
}

static BOOL WINAPI hSetupComm(HANDLE h, DWORD a, DWORD b) { (void)h; (void)a; (void)b; return TRUE; }
static BOOL WINAPI hGetCommState(HANDLE h, LPDCB d)
{
    (void)h; memset(d, 0, sizeof *d); d->DCBlength = sizeof *d;
    d->BaudRate = 115200; d->ByteSize = 8; return TRUE;
}
static BOOL WINAPI hSetCommState(HANDLE h, LPDCB d) { (void)h; (void)d; return TRUE; }
static BOOL WINAPI hSetCommMask(HANDLE h, DWORD m) { (void)h; (void)m; return TRUE; }
static BOOL WINAPI hGetCommTimeouts(HANDLE h, LPCOMMTIMEOUTS t) { (void)h; memset(t, 0, sizeof *t); return TRUE; }
static BOOL WINAPI hSetCommTimeouts(HANDLE h, LPCOMMTIMEOUTS t) { (void)h; (void)t; return TRUE; }
static BOOL WINAPI hEscapeCommFunction(HANDLE h, DWORD f) { (void)h; (void)f; return TRUE; }
static BOOL WINAPI hGetCommModemStatus(HANDLE h, LPDWORD st)
{
    (void)h;
    /* CTS = JVS sense line: high once our board has an address */
    EnterCriticalSection(&g_jvscs);
    *st = g_addr ? MS_CTS_ON : 0;
    LeaveCriticalSection(&g_jvscs);
    return TRUE;
}
static BOOL WINAPI hClearCommError(HANDLE h, LPDWORD err, LPCOMSTAT cs)
{
    (void)h;
    if (err) *err = 0;
    if (cs) {
        memset(cs, 0, sizeof *cs);
        EnterCriticalSection(&g_jvscs);
        cs->cbInQue = (DWORD)(g_rxlen - g_rxpos);
        LeaveCriticalSection(&g_jvscs);
    }
    return TRUE;
}

/* ================================================================== */
/* Direct3D 8 windowed mode                                            */
/* ================================================================== */
typedef HRESULT (STDMETHODCALLTYPE *CreateDevice_t)(IDirect3D8 *, UINT, D3DDEVTYPE, HWND, DWORD,
                                                    D3DPRESENT_PARAMETERS *, IDirect3DDevice8 **);
typedef HRESULT (STDMETHODCALLTYPE *Reset_t)(IDirect3DDevice8 *, D3DPRESENT_PARAMETERS *);
#define AD(a) ((a) == D3DADAPTER_DEFAULT ? g_adapter : (a))   /* the game asks for the default adapter; use the chosen monitor */
static CreateDevice_t oCreateDevice;
static Reset_t oReset;
static IDirect3D8 *g_d3d;

static void patch_ptr(void **slot, void *val)
{
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    *slot = val;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

/* The game picks a 16-bit (R5G6B5) mode. Windows 10+ hides 16-bit modes unless the
 * DWM8And16BitMitigation compat layer is set, and then the game's mode search finds
 * nothing and asks for a 32767x32767 back buffer. So: list every real mode in both
 * 32-bit and 16-bit form, and always create the device with the 32-bit desktop format. */
typedef UINT    (STDMETHODCALLTYPE *GetAdapterModeCount_t)(IDirect3D8 *, UINT);
typedef HRESULT (STDMETHODCALLTYPE *EnumAdapterModes_t)(IDirect3D8 *, UINT, UINT, D3DDISPLAYMODE *);
static GetAdapterModeCount_t oGetAdapterModeCount;
static EnumAdapterModes_t oEnumAdapterModes;

static UINT STDMETHODCALLTYPE hGetAdapterModeCount(IDirect3D8 *d, UINT ad)
{
    return oGetAdapterModeCount(d, AD(ad)) * 2;
}

static HRESULT STDMETHODCALLTYPE hEnumAdapterModes(IDirect3D8 *d, UINT ad, UINT mode, D3DDISPLAYMODE *dm)
{
    UINT real = oGetAdapterModeCount(d, AD(ad));
    if (!real) return D3DERR_INVALIDCALL;
    HRESULT hr = oEnumAdapterModes(d, AD(ad), mode % real, dm);
    if (SUCCEEDED(hr) && mode >= real) dm->Format = D3DFMT_R5G6B5;
    return hr;
}

/* Monitor selection: the game always asks for the default adapter; send every adapter-taking call to the chosen one. */
typedef HRESULT (STDMETHODCALLTYPE *GetAdapterIdentifier_t)(IDirect3D8 *, UINT, DWORD, D3DADAPTER_IDENTIFIER8 *);
typedef HRESULT (STDMETHODCALLTYPE *GetAdapterDisplayMode_t)(IDirect3D8 *, UINT, D3DDISPLAYMODE *);
typedef HRESULT (STDMETHODCALLTYPE *CheckDeviceType_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, BOOL);
typedef HRESULT (STDMETHODCALLTYPE *CheckDeviceFormat_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, DWORD, D3DRESOURCETYPE, D3DFORMAT);
typedef HRESULT (STDMETHODCALLTYPE *CheckDeviceMultiSampleType_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, BOOL, D3DMULTISAMPLE_TYPE);
typedef HRESULT (STDMETHODCALLTYPE *CheckDepthStencilMatch_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT);
typedef HRESULT (STDMETHODCALLTYPE *GetDeviceCaps_t)(IDirect3D8 *, UINT, D3DDEVTYPE, D3DCAPS8 *);
static GetAdapterIdentifier_t oGetAdapterIdentifier;
static GetAdapterDisplayMode_t oGetAdapterDisplayMode;
static CheckDeviceType_t oCheckDeviceType;
static CheckDeviceFormat_t oCheckDeviceFormat;
static CheckDeviceMultiSampleType_t oCheckDeviceMultiSampleType;
static CheckDepthStencilMatch_t oCheckDepthStencilMatch;
static GetDeviceCaps_t oGetDeviceCaps;
static HRESULT STDMETHODCALLTYPE hGetAdapterIdentifier(IDirect3D8 *d, UINT ad, DWORD f, D3DADAPTER_IDENTIFIER8 *i) { return oGetAdapterIdentifier(d, AD(ad), f, i); }
static HRESULT STDMETHODCALLTYPE hGetAdapterDisplayMode(IDirect3D8 *d, UINT ad, D3DDISPLAYMODE *m) { return oGetAdapterDisplayMode(d, AD(ad), m); }
static HRESULT STDMETHODCALLTYPE hCheckDeviceType(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT a, D3DFORMAT b, BOOL w) { return oCheckDeviceType(d, AD(ad), t, a, b, w); }
static HRESULT STDMETHODCALLTYPE hCheckDeviceFormat(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT a, DWORD u, D3DRESOURCETYPE r, D3DFORMAT c) { return oCheckDeviceFormat(d, AD(ad), t, a, u, r, c); }
static HRESULT STDMETHODCALLTYPE hCheckDeviceMultiSampleType(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT f, BOOL w, D3DMULTISAMPLE_TYPE m) { return oCheckDeviceMultiSampleType(d, AD(ad), t, f, w, m); }
static HRESULT STDMETHODCALLTYPE hCheckDepthStencilMatch(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DFORMAT a, D3DFORMAT r, D3DFORMAT s) { return oCheckDepthStencilMatch(d, AD(ad), t, a, r, s); }
static HRESULT STDMETHODCALLTYPE hGetDeviceCaps(IDirect3D8 *d, UINT ad, D3DDEVTYPE t, D3DCAPS8 *c) { return oGetDeviceCaps(d, AD(ad), t, c); }

/* Pick the adapter from [Video] Monitor and list what is available. */
static void choose_monitor(IDirect3D8 *d)
{
    UINT n = IDirect3D8_GetAdapterCount(d);
    for (UINT i = 0; i < n; i++) {
        D3DADAPTER_IDENTIFIER8 id; MONITORINFO mi = { sizeof mi };
        HMONITOR hm = IDirect3D8_GetAdapterMonitor(d, i);
        if (SUCCEEDED(IDirect3D8_GetAdapterIdentifier(d, i, 0, &id)) && hm && GetMonitorInfoA(hm, &mi))
            logf_("d3d: monitor %u = %s, %ldx%ld at (%ld,%ld)%s\n", i + 1, id.Description,
                  mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                  mi.rcMonitor.left, mi.rcMonitor.top, (mi.dwFlags & MONITORINFOF_PRIMARY) ? " (primary)" : "");
    }
    int want = ini_int("Video", "Monitor", 1);
    if (want < 1 || (UINT)want > n) {
        logf_("d3d: Monitor=%d is not available (%u found), using monitor 1\n", want, n);
        want = 1;
    }
    g_adapter = (UINT)(want - 1);
    logf_("d3d: using monitor %u\n", g_adapter + 1);
}

static void fix_format(D3DPRESENT_PARAMETERS *pp)
{
    D3DDISPLAYMODE dm;
    if (g_d3d && SUCCEEDED(IDirect3D8_GetAdapterDisplayMode(g_d3d, g_adapter, &dm)))
        pp->BackBufferFormat = dm.Format;
    else
        pp->BackBufferFormat = D3DFMT_X8R8G8B8;
}

static HWND g_rotwnd;                    /* the game's window while rotation (or KeepAspect fullscreen) is on, else NULL */
static int  g_rcw, g_rch;                /* that window's client size */
static int  g_rbad;                      /* the copy failed once: stop trying, present normally */

static void make_windowed(D3DPRESENT_PARAMETERS *pp, HWND wnd)
{
    fix_format(pp);
    if (g_bufs && pp->BackBufferCount > (UINT)g_bufs) {
        logf_("d3d: back buffers %u -> %d\n", pp->BackBufferCount, g_bufs);
        pp->BackBufferCount = (UINT)g_bufs;
    }
    if (!g_windowed && !g_pipe) return;                          // the original exclusive fullscreen (KeepAspect=0, no rotation)
    int w = pp->BackBufferWidth ? (int)pp->BackBufferWidth : 640;
    int h = pp->BackBufferHeight ? (int)pp->BackBufferHeight : 480;
    const int s = g_winscale > 0 ? g_winscale : 1;
    int cw = w * s, ch = h * s;                                  // the window's client size
    RECT mon = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    MONITORINFO mi = { sizeof mi };
    HMONITOR hm = g_d3d ? IDirect3D8_GetAdapterMonitor(g_d3d, g_adapter) : NULL;
    if (hm && GetMonitorInfoA(hm, &mi)) mon = mi.rcMonitor;
    const int borderless = g_pipe && !g_windowed;                // "fullscreen" with rotation or KeepAspect: a borderless window over the monitor
    if (g_rot == 90 || g_rot == 270) { cw = h * s; ch = w * s; }   // the window follows the turned picture
    if (borderless) { cw = mon.right - mon.left; ch = mon.bottom - mon.top; }
    pp->Windowed = TRUE;
    pp->FullScreen_RefreshRateInHz = 0;
    pp->FullScreen_PresentationInterval = 0;
    if (pp->SwapEffect == D3DSWAPEFFECT_FLIP) pp->SwapEffect = D3DSWAPEFFECT_DISCARD;

    if (wnd) {
        if (borderless) {
            SetWindowLongA(wnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowLongA(wnd, GWL_EXSTYLE, 0);
            SetWindowPos(wnd, HWND_TOP, mon.left, mon.top, cw, ch, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        } else {
            RECT rc = { 0, 0, cw, ch };
            LONG style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
            SetWindowLongA(wnd, GWL_STYLE, style);
            SetWindowLongA(wnd, GWL_EXSTYLE, 0);
            AdjustWindowRect(&rc, (DWORD)style, FALSE);
            int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
            int x = mon.left + ((mon.right - mon.left) - ww) / 2, y = mon.top + ((mon.bottom - mon.top) - wh) / 2;
            if (x < mon.left) x = mon.left;
            if (y < mon.top) y = mon.top;
            SetWindowPos(wnd, HWND_NOTOPMOST, x, y, ww, wh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        }
        SetWindowTextA(wnd, "Castle of Shikigami 3");
    }
    g_rotwnd = g_pipe ? wnd : NULL; g_rcw = cw; g_rch = ch; g_rbad = 0;
    logf_("d3d: %s %dx%d client, game %dx%d (x%d, rotation %d)\n", borderless ? "borderless" : "windowed", cw, ch, w, h, g_winscale, g_rot);
}

/* ---- scanlines -------------------------------------------------------------------------------------------------- */
/* Thin dark alpha-blended strips drawn over a finished frame with the fixed-function pipeline. */
typedef HRESULT (STDMETHODCALLTYPE *Present_t)(IDirect3DDevice8 *, const RECT *, const RECT *, HWND, const RGNDATA *);
static Present_t oPresent;

typedef struct { float x, y, z, rhw; DWORD color; } SLVERT;
#define SL_FVF       (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)
#define SL_MAX_LINES 2048

/* Draws the strips over a W x H target (current render target and viewport), inside the caller's scene and state block. */
static void scan_draw(IDirect3DDevice8 *dev, UINT W, UINT H)
{
    static SLVERT v[SL_MAX_LINES * 6];
    const float fw = (float)W, fh = (float)H;
    const DWORD col = D3DCOLOR_ARGB((DWORD)((g_scan_str * 255 + 50) / 100), 0, 0, 0);
    int len = g_scan_vert ? (int)W : (int)H, n = 0;
    if (len > 4096) len = 4096;
    const float th = (float)g_scan_thick;
    for (int p = g_scan_gap - g_scan_thick; p < len; p += g_scan_gap) {   // each period is bright rows first, then g_scan_thick dark ones
        float x0 = -0.5f, x1 = fw - 0.5f, y0 = (float)p - 0.5f, y1 = (float)p + th - 0.5f;     // pixel centres sit on whole numbers
        if (g_scan_vert) { x0 = (float)p - 0.5f; x1 = (float)p + th - 0.5f; y0 = -0.5f; y1 = fh - 0.5f; }
        const SLVERT q[6] = { { x0, y0, 0, 1, col }, { x1, y0, 0, 1, col }, { x0, y1, 0, 1, col },
                              { x1, y0, 0, 1, col }, { x1, y1, 0, 1, col }, { x0, y1, 0, 1, col } };
        memcpy(&v[n], q, sizeof q);
        n += 6;
    }
    if (!n) return;
    IDirect3DDevice8_SetVertexShader(dev, SL_FVF);
    IDirect3DDevice8_SetPixelShader(dev, 0);
    IDirect3DDevice8_SetTexture(dev, 0, NULL);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_SPECULARENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
    IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, (UINT)(n / 3), v, sizeof(SLVERT));
}

/* Scanlines on the game's own frame (no rotation): capture all state, draw, put every bit of it back. */
static void draw_scanlines(IDirect3DDevice8 *dev)
{
    static int said;
    IDirect3DSurface8 *rt = NULL;
    D3DSURFACE_DESC sd;
    D3DVIEWPORT8 oldvp, vp;
    DWORD block = 0;
    if (g_scan_str <= 0) return;
    if (FAILED(IDirect3DDevice8_GetRenderTarget(dev, &rt)) || !rt) return;
    const HRESULT got = IDirect3DSurface8_GetDesc(rt, &sd);
    IDirect3DSurface8_Release(rt);
    if (FAILED(got) || !sd.Width || !sd.Height) return;
    if (FAILED(IDirect3DDevice8_CreateStateBlock(dev, D3DSBT_ALL, &block))) {
        if (!said) { said = 1; logf_("scanlines: CreateStateBlock failed, overlay skipped\n"); }
        return;
    }
    const int haveVp = SUCCEEDED(IDirect3DDevice8_GetViewport(dev, &oldvp));
    vp.X = 0; vp.Y = 0; vp.Width = sd.Width; vp.Height = sd.Height; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    IDirect3DDevice8_SetViewport(dev, &vp);
    if (SUCCEEDED(IDirect3DDevice8_BeginScene(dev))) {
        scan_draw(dev, sd.Width, sd.Height);
        IDirect3DDevice8_EndScene(dev);
    }
    IDirect3DDevice8_ApplyStateBlock(dev, block);
    IDirect3DDevice8_DeleteStateBlock(dev, block);
    if (haveVp) IDirect3DDevice8_SetViewport(dev, &oldvp);
}

/* ---- rotation --------------------------------------------------------------------------------------------------- */
/* The game is left alone: it draws its 640x480 frame into its own back buffer as always (an earlier version gave it an
   off-screen render target instead, and its 3D polygons came out wrong). Instead of presenting that frame, hPresent copies it to
   system memory, turns and scales it in software (bilinear) into a bitmap the size of the picture, and draws that on the window.
   Used for Rotation=90/180/270 and for fullscreen with KeepAspect=1. Scanlines are applied here, at the output's resolution. */
static IDirect3DSurface8 *g_rsys;        /* system-memory copy of the game's back buffer */
static UINT g_rsw, g_rsh;
static DWORD *g_rdib;                    /* the turned picture */
static size_t g_rdibn;

static DWORD rot_lerp(DWORD a, DWORD b, DWORD t)                  /* t = 0..256 */
{
    const DWORD rb = (((a & 0xFF00FFu) * (256 - t) + (b & 0xFF00FFu) * t) >> 8) & 0xFF00FFu;
    const DWORD g  = (((a & 0x00FF00u) * (256 - t) + (b & 0x00FF00u) * t) >> 8) & 0x00FF00u;
    return rb | g;
}

/* SyncFrames: a 1x1 copy out of the back buffer cannot finish until the GPU has finished every command queued before it,
   so the driver can never run frames ahead of the game. */
static IDirect3DSurface8 *g_syncdst;
static D3DFORMAT g_syncfmt;
static int g_sync_failed;
static void gpu_sync(IDirect3DDevice8 *dev)
{
    if (!g_sync || g_sync_failed) return;
    IDirect3DSurface8 *src = NULL;
    if (FAILED(IDirect3DDevice8_GetBackBuffer(dev, 0, D3DBACKBUFFER_TYPE_MONO, &src)) || !src) { g_sync_failed = 1; return; }
    D3DSURFACE_DESC sd;
    if (SUCCEEDED(IDirect3DSurface8_GetDesc(src, &sd))) {
        if (g_syncdst && g_syncfmt != sd.Format) { IDirect3DSurface8_Release(g_syncdst); g_syncdst = NULL; }
        if (!g_syncdst) {
            if (FAILED(IDirect3DDevice8_CreateImageSurface(dev, 1, 1, sd.Format, &g_syncdst))) g_sync_failed = 1;
            else g_syncfmt = sd.Format;
        }
        const RECT r = { 0, 0, 1, 1 };
        if (g_syncdst && FAILED(IDirect3DDevice8_CopyRects(dev, src, &r, 1, g_syncdst, NULL))) g_sync_failed = 1;
    } else g_sync_failed = 1;
    IDirect3DSurface8_Release(src);
    if (g_sync_failed) logf_("SyncFrames: the 1x1 copy failed, frame sync is off\n");
}

/* Frame limiter. The game does one frame per Present, so it is only at arcade speed on a 60 Hz screen (a 240 Hz one runs it 4x too
   fast); windowed Direct3D 8 has no vsync at all, and the software rotation path skips Present, so it would run flat out.
   [Video] FrameRate (default 60) paces every Present. */
static int g_fps = 60;
static void frame_limit(void)
{
    static LARGE_INTEGER freq, next;
    static LARGE_INTEGER t0; static int frames;                    /* [Debug] Log=1: frames a second, every 5 s */
    if (g_fps <= 0) return;
    LARGE_INTEGER now;
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&next); t0 = next; }
    if (g_log && ++frames >= g_fps * 5) {
        QueryPerformanceCounter(&now);
        logf_("fps: %.1f\n", frames * (double)freq.QuadPart / (double)(now.QuadPart - t0.QuadPart));
        t0 = now; frames = 0;
    }
    const LONGLONG step = freq.QuadPart / g_fps;
    next.QuadPart += step;
    QueryPerformanceCounter(&now);
    if (next.QuadPart < now.QuadPart - step * 4) next = now;      /* fell behind: resync */
    for (;;) {
        QueryPerformanceCounter(&now);
        const LONGLONG left = next.QuadPart - now.QuadPart;
        if (left <= 0) break;
        if (left > freq.QuadPart / 500) Sleep(1); else SwitchToThread();
    }
}

static int rot_blit(IDirect3DDevice8 *dev)
{
    IDirect3DSurface8 *bb = NULL;
    D3DSURFACE_DESC sd;
    D3DLOCKED_RECT lr;
    const int cw = g_rcw, ch = g_rch;
    if (!g_rotwnd || cw < 8 || ch < 8 || g_rbad) return 0;
    if (FAILED(IDirect3DDevice8_GetBackBuffer(dev, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return 0;
    if (FAILED(IDirect3DSurface8_GetDesc(bb, &sd)) || (sd.Format != D3DFMT_X8R8G8B8 && sd.Format != D3DFMT_A8R8G8B8)) {
        logf_("rotation: back buffer format %d is not 32-bit, rotation is off\n", (int)sd.Format);
        IDirect3DSurface8_Release(bb); g_rbad = 1; return 0;
    }
    if (!g_rsys || g_rsw != sd.Width || g_rsh != sd.Height) {
        if (g_rsys) { IDirect3DSurface8_Release(g_rsys); g_rsys = NULL; }
        if (FAILED(IDirect3DDevice8_CreateImageSurface(dev, sd.Width, sd.Height, sd.Format, &g_rsys))) {
            logf_("rotation: CreateImageSurface failed, rotation is off\n"); IDirect3DSurface8_Release(bb); g_rbad = 1; return 0;
        }
        g_rsw = sd.Width; g_rsh = sd.Height;
    }
    const HRESULT cr = IDirect3DDevice8_CopyRects(dev, bb, NULL, 0, g_rsys, NULL);
    IDirect3DSurface8_Release(bb);
    if (FAILED(cr)) { logf_("rotation: CopyRects from the back buffer failed (%08lX), rotation is off\n", (unsigned long)cr); g_rbad = 1; return 0; }
    if (FAILED(IDirect3DSurface8_LockRect(g_rsys, &lr, NULL, D3DLOCK_READONLY))) return 0;

    const int W = (int)g_rsw, H = (int)g_rsh, pitch = lr.Pitch / 4;
    const DWORD *src = (const DWORD *)lr.pBits;

    // the turned picture's size, fitted into the window and centred (black bars around it)
    const int swap = (g_rot == 90 || g_rot == 270);
    const double pw = swap ? H : W, ph = swap ? W : H;
    double sc = (double)cw / pw; if ((double)ch / ph < sc) sc = (double)ch / ph;
    int dw = (int)(pw * sc + 0.5), dh = (int)(ph * sc + 0.5);
    if (dw > cw) dw = cw;
    if (dh > ch) dh = ch;
    if (dw < 1 || dh < 1) { IDirect3DSurface8_UnlockRect(g_rsys); return 0; }
    const int offx = (cw - dw) / 2, offy = (ch - dh) / 2;
    if (g_rdibn < (size_t)dw * dh) {
        free(g_rdib); g_rdibn = (size_t)dw * dh; g_rdib = (DWORD *)malloc(g_rdibn * sizeof(DWORD));
    }
    if (!g_rdib) { IDirect3DSurface8_UnlockRect(g_rsys); return 0; }

    // Where each output column / row samples the game's frame (bilinear, 8-bit weights). For 90 and 270 the game's x follows the
    // output row and its y the output column; for 0 and 180 each follows its own.
    //   0: game (x, y) = (X, Y)   90: (1 - Y, X)   180: (1 - X, 1 - Y)   270: (Y, 1 - X)   with X, Y the output position 0..1
    static int *ci, *cf, *ri, *rf, tabw, tabh;
    if (tabw < dw) { free(ci); free(cf); ci = (int *)malloc(dw * sizeof(int)); cf = (int *)malloc(dw * sizeof(int)); tabw = dw; }
    if (tabh < dh) { free(ri); free(rf); ri = (int *)malloc(dh * sizeof(int)); rf = (int *)malloc(dh * sizeof(int)); tabh = dh; }
    for (int ox = 0; ox < dw; ox++) {
        const double X = (ox + 0.5) / dw;
        const double u = (g_rot == 180 || g_rot == 270) ? 1.0 - X : X;      // 0, 180: game x; 90: game y = X; 270: game y = 1 - X
        const int n = swap ? H : W;
        double pos = u * n - 0.5; if (pos < 0) pos = 0; if (pos > n - 1) pos = n - 1;
        ci[ox] = (int)pos; cf[ox] = (int)((pos - ci[ox]) * 256.0 + 0.5);
    }
    for (int oy = 0; oy < dh; oy++) {
        const double Y = (oy + 0.5) / dh;
        const double v = (g_rot == 90 || g_rot == 180) ? 1.0 - Y : Y;       // 0, 180: game y; 90: game x = 1 - Y; 270: game x = Y
        const int n = swap ? W : H;
        double pos = v * n - 0.5; if (pos < 0) pos = 0; if (pos > n - 1) pos = n - 1;
        ri[oy] = (int)pos; rf[oy] = (int)((pos - ri[oy]) * 256.0 + 0.5);
    }

    // scanlines at the output's own resolution: every g_scan_gap-th line, the last g_scan_thick of each period dark
    const int scans = g_scan && g_scan_str > 0;
    const DWORD dark = scans ? (DWORD)((g_scan_str * 256 + 50) / 100) : 0;       // 0..256 how much of the picture is lost

    for (int oy = 0; oy < dh; oy++) {
        DWORD *dst = g_rdib + (size_t)oy * dw;
        for (int ox = 0; ox < dw; ox++) {
            int x0, y0, fx, fy;
            if (swap) { x0 = ri[oy]; fx = rf[oy]; y0 = ci[ox]; fy = cf[ox]; }
            else      { x0 = ci[ox]; fx = cf[ox]; y0 = ri[oy]; fy = rf[oy]; }
            const int x1 = x0 + 1 < W ? x0 + 1 : x0, y1 = y0 + 1 < H ? y0 + 1 : y0;
            const DWORD *r0 = src + (size_t)y0 * pitch, *r1 = src + (size_t)y1 * pitch;
            DWORD c = rot_lerp(rot_lerp(r0[x0], r0[x1], (DWORD)fx), rot_lerp(r1[x0], r1[x1], (DWORD)fx), (DWORD)fy);
            if (scans && (((g_scan_vert ? ox : oy) % g_scan_gap) >= g_scan_gap - g_scan_thick)) c = rot_lerp(c, 0, dark);
            dst[ox] = c;
        }
    }
    IDirect3DSurface8_UnlockRect(g_rsys);

    BITMAPINFO bi; memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = dw; bi.bmiHeader.biHeight = -dh;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(g_rotwnd);
    if (dc) {
        static unsigned frame;
        if ((frame++ % 30) == 0 && (dw < cw || dh < ch)) {          // the bars; Windows may paint over them, so redo now and then
            RECT rc = { 0, 0, cw, ch };
            FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        SetDIBitsToDevice(dc, offx, offy, (DWORD)dw, (DWORD)dh, 0, 0, 0, (UINT)dh, g_rdib, &bi, DIB_RGB_COLORS);
        ReleaseDC(g_rotwnd, dc);
    }
    return 1;
}


static HRESULT STDMETHODCALLTYPE hPresent(IDirect3DDevice8 *dev, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *rgn)
{
    if (g_rotwnd && rot_blit(dev)) { frame_limit(); return D3D_OK; }       // turned and drawn on the window instead of presenting
    draw_scanlines(dev);
    const HRESULT hr = oPresent(dev, src, dst, wnd, rgn);
    gpu_sync(dev);
    frame_limit();                                                         // the game runs one frame per Present: on a 120/144/240 Hz screen that is too fast
    return hr;
}

static HRESULT STDMETHODCALLTYPE hReset(IDirect3DDevice8 *dev, D3DPRESENT_PARAMETERS *pp)
{
    if (g_rsys) { IDirect3DSurface8_Release(g_rsys); g_rsys = NULL; }     // default-pool surfaces must be gone before a Reset
    if (g_syncdst) { IDirect3DSurface8_Release(g_syncdst); g_syncdst = NULL; }
    make_windowed(pp, pp->hDeviceWindow);
    return oReset(dev, pp);
}

static HRESULT STDMETHODCALLTYPE hCreateDevice(IDirect3D8 *d3d, UINT ad, D3DDEVTYPE type, HWND focus,
                                               DWORD flags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice8 **out)
{
    logf_("d3d: CreateDevice %ux%u fmt %d windowed %d, %u back buffer(s), swap %d, flags %08lX, interval %u\n",
          pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, pp->Windowed, pp->BackBufferCount,
          (int)pp->SwapEffect, (unsigned long)pp->Flags, pp->FullScreen_PresentationInterval);
    timeBeginPeriod(1);                                            // 1 ms timer and Sleep resolution for the whole run
    make_windowed(pp, pp->hDeviceWindow ? pp->hDeviceWindow : focus);
    HRESULT hr = oCreateDevice(d3d, AD(ad), type, focus, flags, pp, out);
    logf_("d3d: CreateDevice -> %08lX\n", (unsigned long)hr);
    if (SUCCEEDED(hr)) { HWND w = pp->hDeviceWindow ? pp->hDeviceWindow : focus; if (w) SetForegroundWindow(w); }   /* a restarted game must get the keyboard */
    if (SUCCEEDED(hr) && *out && !oReset) {
        oReset = (Reset_t)(*out)->lpVtbl->Reset;
        patch_ptr((void **)&(*out)->lpVtbl->Reset, (void *)hReset);
    }
    if (SUCCEEDED(hr) && *out && (g_scan || g_pipe || g_sync || g_fps > 0) && !oPresent) {
        oPresent = (Present_t)(*out)->lpVtbl->Present;
        patch_ptr((void **)&(*out)->lpVtbl->Present, (void *)hPresent);
        logf_("d3d: Present hooked, frame limit %d\n", g_fps);
        if (g_scan) logf_("scanlines: on, strength %d, every %d px, %s\n", g_scan_str, g_scan_gap, g_scan_vert ? "vertical" : "horizontal");
    }
    return hr;
}

static IDirect3D8 *WINAPI hDirect3DCreate8(UINT sdk)
{
    IDirect3D8 *d = oDirect3DCreate8(sdk);
    if (d && !oCreateDevice) {
        g_d3d = d;
        oCreateDevice = (CreateDevice_t)d->lpVtbl->CreateDevice;
        oGetAdapterModeCount = (GetAdapterModeCount_t)d->lpVtbl->GetAdapterModeCount;
        oEnumAdapterModes = (EnumAdapterModes_t)d->lpVtbl->EnumAdapterModes;
        choose_monitor(d);
        oGetAdapterIdentifier = (GetAdapterIdentifier_t)d->lpVtbl->GetAdapterIdentifier;
        oGetAdapterDisplayMode = (GetAdapterDisplayMode_t)d->lpVtbl->GetAdapterDisplayMode;
        oCheckDeviceType = (CheckDeviceType_t)d->lpVtbl->CheckDeviceType;
        oCheckDeviceFormat = (CheckDeviceFormat_t)d->lpVtbl->CheckDeviceFormat;
        oCheckDeviceMultiSampleType = (CheckDeviceMultiSampleType_t)d->lpVtbl->CheckDeviceMultiSampleType;
        oCheckDepthStencilMatch = (CheckDepthStencilMatch_t)d->lpVtbl->CheckDepthStencilMatch;
        oGetDeviceCaps = (GetDeviceCaps_t)d->lpVtbl->GetDeviceCaps;
        patch_ptr((void **)&d->lpVtbl->GetAdapterIdentifier, (void *)hGetAdapterIdentifier);
        patch_ptr((void **)&d->lpVtbl->GetAdapterDisplayMode, (void *)hGetAdapterDisplayMode);
        patch_ptr((void **)&d->lpVtbl->CheckDeviceType, (void *)hCheckDeviceType);
        patch_ptr((void **)&d->lpVtbl->CheckDeviceFormat, (void *)hCheckDeviceFormat);
        patch_ptr((void **)&d->lpVtbl->CheckDeviceMultiSampleType, (void *)hCheckDeviceMultiSampleType);
        patch_ptr((void **)&d->lpVtbl->CheckDepthStencilMatch, (void *)hCheckDepthStencilMatch);
        patch_ptr((void **)&d->lpVtbl->GetDeviceCaps, (void *)hGetDeviceCaps);
        patch_ptr((void **)&d->lpVtbl->CreateDevice, (void *)hCreateDevice);
        patch_ptr((void **)&d->lpVtbl->GetAdapterModeCount, (void *)hGetAdapterModeCount);
        patch_ptr((void **)&d->lpVtbl->EnumAdapterModes, (void *)hEnumAdapterModes);
    }
    return d;
}

/* ================================================================== */
/* IAT patching                                                        */
/* ================================================================== */
static int hook_iat(HMODULE mod, const char *dll, const char *fn, void *hook, void **orig)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    for (IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (lstrcmpiA((char *)(base + imp->Name), dll)) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA *addrs = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((char *)ibn->Name, fn)) continue;
            if (orig) *orig = (void *)addrs->u1.Function;
            patch_ptr((void **)&addrs->u1.Function, hook);
            return 1;
        }
    }
    return 0;
}

#define HOOK(dll, name) do { \
        if (!hook_iat(exe, dll, #name, (void *)h##name, (void **)&o##name)) logf_("hook %s!%s: not found\n", dll, #name); \
    } while (0)
#define HOOKN(dll, name) do { \
        if (!hook_iat(exe, dll, #name, (void *)h##name, NULL)) logf_("hook %s!%s: not found\n", dll, #name); \
    } while (0)

static void install(void)
{
    HMODULE exe = GetModuleHandleA(NULL);
    char *slash;

    GetModuleFileNameA(exe, g_dir, sizeof g_dir);
    if ((slash = strrchr(g_dir, '\\'))) slash[1] = 0;
    snprintf(g_ini, sizeof g_ini, "%ss3_shim.ini", g_dir);
    snprintf(g_savedir, sizeof g_savedir, "%ssave\\", g_dir);
    CreateDirectoryA(g_savedir, NULL);

    snprintf(g_logpath, sizeof g_logpath, "%ss3_shim.log", g_dir);

    if (GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = fopen(g_ini, "wb");
        if (f) { fwrite(DEFAULT_INI, 1, sizeof DEFAULT_INI - 1, f); fclose(f); }
    }
    if (ini_int("Debug", "Log", 0)) g_log = fopen(g_logpath, "w");
    g_windowed = ini_int("Video", "Windowed", 1);
    g_winscale = ini_int("Video", "WindowScale", 1);
    g_rot      = ini_int("Video", "Rotation", 0);
    g_sync     = ini_int("Video", "SyncFrames", 1);
    g_fps      = ini_int("Video", "FrameRate", 60);
    g_bufs     = ini_int("Video", "BackBuffers", 1);
    if (g_bufs < 0) g_bufs = 0;
    if (g_rot != 90 && g_rot != 180 && g_rot != 270) g_rot = 0;
    g_keep     = ini_int("Video", "KeepAspect", 1) != 0;
    g_exclusive = !g_windowed && ini_int("Video", "Exclusive", 0) != 0;
    if (g_exclusive) { g_rot = 0; g_keep = 0; }
    g_pipe     = g_rot || (!g_windowed && g_keep);
    g_scan     = ini_int("Video", "Scanlines", 0);
    g_scan_str = ini_int("Video", "ScanlineStrength", 40);
    g_scan_gap = ini_int("Video", "ScanlineSpacing", 2);
    g_scan_thick = ini_int("Video", "ScanlineThickness", 1);
    g_scan_vert = ini_int("Video", "ScanlineDirection", 0) != 0;
    if (g_scan_str > 100) g_scan_str = 100;
    if (g_scan_gap < 2) g_scan_gap = 2;
    if (g_scan_gap > 64) g_scan_gap = 64;
    if (g_scan_thick < 1) g_scan_thick = 1;
    if (g_scan_thick > g_scan_gap - 1) g_scan_thick = g_scan_gap - 1;
    g_logjvs   = ini_int("Debug", "LogJVS", 0);
    g_crashlog = ini_int("Debug", "CrashLog", 1);
    if (g_crashlog) { AddVectoredExceptionHandler(1, crash_veh); SetUnhandledExceptionFilter(crash_uef); }
    g_gamepid  = GetCurrentProcessId();
    load_input_config();
    /* joystick scan is deferred to the first input poll: WinMM joy* calls are not safe under the loader lock in DllMain */
    g_joyid[0] = g_joyid[1] = (UINT)-1; g_joyscan = GetTickCount() - 10000;
    logf_("s3_shim: dir %s, save %s, windowed %d, exclusive %d\n", g_dir, g_savedir, g_windowed, g_exclusive);

    HOOK("KERNEL32.dll", CreateFileA);
    HOOK("KERNEL32.dll", WriteFile);
    HOOK("KERNEL32.dll", ReadFile);
    HOOK("KERNEL32.dll", CloseHandle);
    HOOK("KERNEL32.dll", FindFirstFileA);
    HOOK("KERNEL32.dll", GetDriveTypeA);
    HOOKN("KERNEL32.dll", SetupComm);
    HOOKN("KERNEL32.dll", GetCommState);
    HOOKN("KERNEL32.dll", SetCommState);
    HOOKN("KERNEL32.dll", SetCommMask);
    HOOKN("KERNEL32.dll", GetCommTimeouts);
    HOOKN("KERNEL32.dll", SetCommTimeouts);
    HOOKN("KERNEL32.dll", EscapeCommFunction);
    HOOKN("KERNEL32.dll", GetCommModemStatus);
    HOOKN("KERNEL32.dll", ClearCommError);
    HOOKN("USER32.dll", ChangeDisplaySettingsA);
    HOOK("USER32.dll", PostMessageA);
    HOOK("KERNEL32.dll", ExitProcess);
}

/* ================================================================== */
/* d3d8 proxy                                                          */
/* ================================================================== */
/* game.exe imports Direct3DCreate8 from d3d8.dll but nothing from dinput8, so this DLL is d3d8.dll itself:  */
/* it loads the system d3d8.dll, wraps Direct3DCreate8 (hDirect3DCreate8 above) and forwards the rest.        */
static HMODULE real_d3d8(void)
{
    static HMODULE real;
    if (!real) {
        char path[MAX_PATH];
        GetSystemDirectoryA(path, sizeof path);   /* SysWOW64 for this 32-bit process */
        strcat(path, "\\d3d8.dll");
        real = LoadLibraryA(path);
    }
    return real;
}

__declspec(dllexport) IDirect3D8 *WINAPI Direct3DCreate8(UINT sdk)
{
    if (!oDirect3DCreate8) {
        HMODULE r = real_d3d8();
        if (r) oDirect3DCreate8 = (IDirect3D8 *(WINAPI *)(UINT))GetProcAddress(r, "Direct3DCreate8");
        if (!oDirect3DCreate8) return NULL;
    }
    return hDirect3DCreate8(sdk);
}

__declspec(dllexport) void WINAPI DebugSetMute(void) { }   /* the game looks this up in d3d8d.dll; a no-op is enough */

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_logcs);
        InitializeCriticalSection(&g_jvscs);
        install();
    } else if (reason == DLL_PROCESS_DETACH && g_crashlog) {
        logf_("shim unloaded: process %s\n", res ? "is exiting" : "released the DLL");
    }
    return TRUE;
}
