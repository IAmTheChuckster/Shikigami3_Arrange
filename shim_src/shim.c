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
static volatile unsigned g_menu_in;   /* both players' inputs as last polled by the game, for the mode select */
static int g_insel, g_home = -1, g_partner = -1;   /* on character select; player 1's character; the partner */
static int g_pick;   /* 0 = player 1 character, 1 = form, 2 = player 2 joining, 3 = second pick, 4 = drop player 2 */
static void dc_filter(unsigned *p0, unsigned *p1);   /* Dramatic Change: second pick on character select */
static int  g_smooth;             /* [Video] Smoothing: bilinear (1) or hard pixels (0) in the software blit */
static int  g_exclusive;          /* [Video] Exclusive: with Windowed=0, real exclusive fullscreen whatever KeepAspect says (TateMode=0 overrides it) */
static int  g_winscale;
static int  g_sync;               /* [Video] SyncFrames: wait for the GPU after each Present */
static int  g_bufs = 1;           /* [Video] BackBuffers: most back buffers the game may use, 0 = leave its choice */
static int  g_rot;                /* from [Video] TateMode: 90 when it is 0, else 0 */
static int  g_keep = 1;           /* [Video] KeepAspect: with Windowed=0, a borderless window over the monitor and a picture that keeps its shape */
static int  g_pipe;               /* Present is replaced by a software blit that turns and/or fits the frame: rotation (TateMode=0), or fullscreen with KeepAspect */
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
"; switched to 640x480, and KeepAspect is ignored. It has no effect with TateMode=0, which needs a borderless window. 0 = KeepAspect decides.\r\n"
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
"; TateMode is on/off (0 or 1): 1 (default) = the picture is left as the game draws it, on its side, for a monitor that is\r\n"
"; physically turned (tate). 0 = the shim turns it 90 degrees so it stands upright on a normal landscape screen. With\r\n"
"; Windowed=0 and TateMode=0 you get a borderless window covering the monitor, the picture centred in it.\r\n"
"TateMode=1\r\n"
"\r\n"
"; Smoothing is on/off (0 or 1): 0 (default) = hard pixels, 1 = the picture is filtered when the shim enlarges it. It only\r\n"
"; applies where the shim draws the picture itself: TateMode=0, or Windowed=0 with KeepAspect=1.\r\n"
"Smoothing=0\r\n"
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
"Button5=LB\r\n"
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
"Button5=5\r\n"
"Start=10\r\n"
"Coin=9\r\n"
"Service=0\r\n"
"Test=0\r\n"
"\r\n"
"[Keyboard]\r\n"
"; player 1, virtual-key codes in hex. Default: arrows, Z X C V B = buttons 1-5 (5 = character change), 1 = start, 5 = coin,\r\n"
"; F1 = service, F2 = test menu\r\n"
"Up=26\r\nDown=28\r\nLeft=25\r\nRight=27\r\n"
"Button1=5A\r\nButton2=58\r\nButton3=43\r\nButton4=56\r\nButton5=42\r\n"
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
enum { IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT, IN_B1, IN_B2, IN_B3, IN_B4, IN_B5,
       IN_START, IN_COIN, IN_SERVICE, IN_TEST, IN_COUNT };
static const char *IN_NAMES[IN_COUNT] = { "Up","Down","Left","Right","Button1","Button2",
    "Button3","Button4","Button5","Start","Coin","Service","Test" };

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
    if (m & (1u << IN_B5))      b |= 0x20;   /* push 5: character change in Dramatic Change Mode */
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
    g_menu_in = p0 | p1;
    dc_filter(&p0, &p1);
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

/* During Dramatic Change's second pick the cursor should read a pink 1P, not 2P. The select
 * screen's sprite sheet (csel02new, 512x512) is repainted in place and put back afterwards,
 * so a real two-player game is unaffected. 1P's blue becomes pink by rotating the channels. */
typedef HRESULT (STDMETHODCALLTYPE *SetTexture_t)(IDirect3DDevice8 *, DWORD, IDirect3DBaseTexture8 *);
static SetTexture_t oSetTexture;
#define MARK_W 90
#define MARK_H 29
static IDirect3DTexture8 *g_sheet;          /* repainted sheet, referenced until restored */
static DWORD g_sheet_2p[MARK_H][MARK_W];

static void marker_restore(void) {
    D3DLOCKED_RECT lr;
    if (!g_sheet) return;
    if (SUCCEEDED(IDirect3DTexture8_LockRect(g_sheet, 0, &lr, NULL, 0))) {
        for (int y = 0; y < MARK_H; y++)
            memcpy((BYTE *)lr.pBits + y * lr.Pitch + 239 * 4, g_sheet_2p[y], MARK_W * 4);
        IDirect3DTexture8_UnlockRect(g_sheet, 0);
    }
    IDirect3DTexture8_Release(g_sheet);
    g_sheet = NULL;
}

static void marker_repaint(IDirect3DBaseTexture8 *base) {
    IDirect3DTexture8 *tex = (IDirect3DTexture8 *)base;
    D3DSURFACE_DESC d;
    D3DLOCKED_RECT lr;
    if (IDirect3DBaseTexture8_GetType(base) != D3DRTYPE_TEXTURE) return;
    if (FAILED(IDirect3DTexture8_GetLevelDesc(tex, 0, &d))) return;
    if (d.Width != 512 || d.Height != 512 || d.Format != D3DFMT_A8R8G8B8) return;
    if (FAILED(IDirect3DTexture8_LockRect(tex, 0, &lr, NULL, 0))) return;
#define PX(x, y) (*(DWORD *)((BYTE *)lr.pBits + (y) * lr.Pitch + (x) * 4))
    const DWORD one = PX(170, 11), two = PX(260, 11);
    if ((one & 0xFF) > ((one >> 16) & 0xFF) + 60 && ((two >> 16) & 0xFF) > (two & 0xFF) + 40 && (one >> 24) > 200) {
        for (int y = 0; y < MARK_H; y++)
            for (int x = 0; x < MARK_W; x++) {
                g_sheet_2p[y][x] = PX(239 + x, y);
                const DWORD c = x >= 1 && x <= 86 ? PX(152 + x - 1, y) : 0;
                const DWORD r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
                PX(239 + x, y) = (c & 0xFF000000) | (b << 16) | (r << 8) | g;
            }
        IDirect3DTexture8_AddRef(tex);
        g_sheet = tex;
        logf_("pick: cursor repainted\n");
    }
#undef PX
    IDirect3DTexture8_UnlockRect(tex, 0);
}

static HRESULT STDMETHODCALLTYPE hSetTexture(IDirect3DDevice8 *dev, DWORD stage, IDirect3DBaseTexture8 *tex) {
    if (tex && !g_sheet && (g_pick == 2 || g_pick == 3)) marker_repaint(tex);
    return oSetTexture(dev, stage, tex);
}
static Present_t oPresent;

/* Swap effect, as in the 360's Dramatic Change: the new ship shows as a white silhouette and white
 * sparkles rise from it. The game poses the model itself and draws it with an identity world matrix,
 * so the ship's parts are the draws whose vertices lie around the ship. */
#define FX_FRAMES  75
#define FX_WHITE   36           /* silhouette while the first 36 frames run */
#define FX_RADIUS  60.0f
#define FX_MIN_VERTS 24         /* leaves out bullet and effect quads */
static int g_fx;                /* frames left */
static float g_fxpos[3];        /* ship position this frame */
static float g_fxat[2], g_fxup[2];  /* on screen: the ship, and the game's "up" per 1/480 of the picture */
static int g_fxseen, g_fxhits;

typedef HRESULT (STDMETHODCALLTYPE *Draw_t)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *DrawIdx_t)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, UINT, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *DrawUP_t)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, const void *, UINT);
typedef HRESULT (STDMETHODCALLTYPE *DrawIdxUP_t)(IDirect3DDevice8 *, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void *, D3DFORMAT, const void *, UINT);
static Draw_t oDraw;
static DrawIdx_t oDrawIdx;
static DrawUP_t oDrawUP;
static DrawIdxUP_t oDrawIdxUP;

static int fx_project(const D3DMATRIX *v, const D3DMATRIX *p, const D3DVIEWPORT8 *vp, const float in[3], float out[2]) {
    float a[4] = { in[0], in[1], in[2], 1.0f }, b[4], c[4];
    for (int j = 0; j < 4; j++) b[j] = a[0] * v->m[0][j] + a[1] * v->m[1][j] + a[2] * v->m[2][j] + a[3] * v->m[3][j];
    for (int j = 0; j < 4; j++) c[j] = b[0] * p->m[0][j] + b[1] * p->m[1][j] + b[2] * p->m[2][j] + b[3] * p->m[3][j];
    if (c[3] < 0.001f) return 0;
    out[0] = vp->X + (c[0] / c[3] * 0.5f + 0.5f) * vp->Width;
    out[1] = vp->Y + (0.5f - c[1] / c[3] * 0.5f) * vp->Height;
    return 1;
}

/* Returns 1 and turns the current draw white when it belongs to the ship. */
static int fx_near(const void *vertex) {
    const float *at = (const float *)vertex;
    return fabsf(at[0] - g_fxpos[0]) <= FX_RADIUS && fabsf(at[1] - g_fxpos[1]) <= FX_RADIUS;
}
/* is the middle vertex of this vertex-buffer draw next to the ship? */
static int fx_near_vb(IDirect3DDevice8 *dev, UINT first, UINT count, int indexed) {
    IDirect3DVertexBuffer8 *vb = NULL;
    IDirect3DIndexBuffer8 *ib = NULL;
    UINT stride = 0, base = 0;
    int near_ship = 0;
    if (indexed && SUCCEEDED(IDirect3DDevice8_GetIndices(dev, &ib, &base)) && ib) IDirect3DIndexBuffer8_Release(ib);
    if (FAILED(IDirect3DDevice8_GetStreamSource(dev, 0, &vb, &stride)) || !vb) return 0;
    BYTE *data = NULL;
    if (stride >= 12 && SUCCEEDED(IDirect3DVertexBuffer8_Lock(vb, (base + first + count / 2) * stride, stride, &data, D3DLOCK_READONLY))) {
        near_ship = fx_near(data);
        IDirect3DVertexBuffer8_Unlock(vb);
    }
    IDirect3DVertexBuffer8_Release(vb);
    return near_ship;
}

/* Turns the current draw white; the caller has already matched it to the ship. */
static int fx_begin(IDirect3DDevice8 *dev, DWORD saved[4]) {
    D3DMATRIX w, v, p;
    D3DVIEWPORT8 vp;
    if (FAILED(IDirect3DDevice8_GetTransform(dev, D3DTS_WORLD, &w)) || w.m[3][0] || w.m[3][1] || w.m[3][2]) return 0;
    if (!g_fxseen && SUCCEEDED(IDirect3DDevice8_GetTransform(dev, D3DTS_VIEW, &v)) &&
        SUCCEEDED(IDirect3DDevice8_GetTransform(dev, D3DTS_PROJECTION, &p)) &&
        SUCCEEDED(IDirect3DDevice8_GetViewport(dev, &vp))) {
        const float above[3] = { g_fxpos[0], g_fxpos[1] - 50.0f, g_fxpos[2] };
        float a[2], b[2];
        if (fx_project(&v, &p, &vp, g_fxpos, a) && fx_project(&v, &p, &vp, above, b)) {
            const float dx = b[0] - a[0], dy = b[1] - a[1], len = sqrtf(dx * dx + dy * dy);
            if (len > 0.5f) { g_fxat[0] = a[0]; g_fxat[1] = a[1]; g_fxup[0] = dx / len; g_fxup[1] = dy / len; g_fxseen = 1; }
        }
    }
    g_fxhits++;
    IDirect3DDevice8_GetTextureStageState(dev, 0, D3DTSS_COLOROP, &saved[0]);
    IDirect3DDevice8_GetTextureStageState(dev, 0, D3DTSS_COLORARG1, &saved[1]);
    IDirect3DDevice8_GetTextureStageState(dev, 1, D3DTSS_COLOROP, &saved[2]);
    IDirect3DDevice8_GetRenderState(dev, D3DRS_TEXTUREFACTOR, &saved[3]);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_TEXTUREFACTOR, 0xFFFFFFFF);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    return 1;
}
static void fx_end(IDirect3DDevice8 *dev, const DWORD saved[4]) {
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, saved[0]);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, saved[1]);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, saved[2]);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_TEXTUREFACTOR, saved[3]);
}
#define FX_WRAP(match, call) do { DWORD s[4]; const int on = g_fx > FX_FRAMES - FX_WHITE && (match) && fx_begin(dev, s); const HRESULT hr = call; if (on) fx_end(dev, s); return hr; } while (0)
static HRESULT STDMETHODCALLTYPE hDraw(IDirect3DDevice8 *dev, D3DPRIMITIVETYPE t, UINT a, UINT b)
{ FX_WRAP(t != D3DPT_POINTLIST && b * 3 >= FX_MIN_VERTS && fx_near_vb(dev, a, b, 0), oDraw(dev, t, a, b)); }
static HRESULT STDMETHODCALLTYPE hDrawIdx(IDirect3DDevice8 *dev, D3DPRIMITIVETYPE t, UINT a, UINT b, UINT c, UINT d)
{ FX_WRAP(b >= FX_MIN_VERTS && fx_near_vb(dev, a, b, 1), oDrawIdx(dev, t, a, b, c, d)); }
static HRESULT STDMETHODCALLTYPE hDrawUP(IDirect3DDevice8 *dev, D3DPRIMITIVETYPE t, UINT a, const void *b, UINT c)
{ FX_WRAP(a * 3 >= FX_MIN_VERTS && c >= 12 && fx_near(b), oDrawUP(dev, t, a, b, c)); }
static HRESULT STDMETHODCALLTYPE hDrawIdxUP(IDirect3DDevice8 *dev, D3DPRIMITIVETYPE t, UINT a, UINT b, UINT c,
                                            const void *d, D3DFORMAT e, const void *f, UINT g)
{ FX_WRAP(b >= FX_MIN_VERTS && g >= 12 && fx_near((const BYTE *)f + (a + b / 2) * g), oDrawIdxUP(dev, t, a, b, c, d, e, f, g)); }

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
    if (!g_scan || g_scan_str <= 0) return;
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
   Used for TateMode=0 and for fullscreen with KeepAspect=1. Scanlines are applied here, at the output's resolution. */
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
        if (!g_smooth) { pos = (int)(u * n); if (pos > n - 1) pos = n - 1; }
        ci[ox] = (int)pos; cf[ox] = (int)((pos - ci[ox]) * 256.0 + 0.5);
    }
    for (int oy = 0; oy < dh; oy++) {
        const double Y = (oy + 0.5) / dh;
        const double v = (g_rot == 90 || g_rot == 180) ? 1.0 - Y : Y;       // 0, 180: game y; 90: game x = 1 - Y; 270: game x = Y
        const int n = swap ? W : H;
        double pos = v * n - 0.5; if (pos < 0) pos = 0; if (pos > n - 1) pos = n - 1;
        if (!g_smooth) { pos = (int)(v * n); if (pos > n - 1) pos = n - 1; }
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


/* ---- mode select ------------------------------------------------------------------------------------------------ */
/* game.exe patched by the web patcher (index.html) no longer draws "PRESS START BUTTON TO START" on the title once there is
   a credit; it sets the byte at MS_FLAG instead. While that keeps happening the shim draws ORIGINAL ARCADE and DRAMATIC
   CHANGE MODE there, with an arrow on the highlighted one (Up/Down to choose). The choice is kept at MS_CHOICE
   (0 = original, 1 = dramatic change) for the game patch to use. Both addresses are unused padding at the end of .data. */
#define MS_FLAG   ((volatile BYTE *)0x727FF0)
#define MS_CHOICE ((volatile DWORD *)0x727FF4)
enum { MS_TW = 512, MS_TH = 128 };
static IDirect3DTexture8 *g_mstex;
static int g_mssel, g_msdrawn = -1, g_msfail;

static int ms_patched(void)
{
    static int known = -1;
    static const BYTE sig[7] = { 0xC6, 0x05, 0xF0, 0x7F, 0x72, 0x00, 0x01 };   /* mov byte [MS_FLAG], 1 */
    if (known < 0) {
        known = !IsBadReadPtr((void *)0x472CBE, sizeof sig) && !memcmp((void *)0x472CBE, sig, sizeof sig);
        logf_("mode select: patched game.exe %s\n", known ? "found" : "not found");
    }
    return known;
}

/* white text with a black outline, rendered with GDI, turned into an ARGB texture */
static void ms_fill(DWORD *px, int pitch, int sel, const WCHAR *const name[2])
{
    BITMAPINFO bi; memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = MS_TW; bi.bmiHeader.biHeight = -MS_TH;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    DWORD *bits = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    HFONT font = CreateFontW(34, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Arial");
    if (dc && bmp && bits && font) {
        SelectObject(dc, bmp); SelectObject(dc, font); SetBkMode(dc, TRANSPARENT);
        for (int y = 0; y < MS_TH; y++) for (int x = 0; x < MS_TW; x++) px[y * pitch + x] = 0;
        for (int pass = 0; pass < 2; pass++) {             /* 0 = coverage of the outline, 1 = of the letters */
            memset(bits, 0, MS_TW * MS_TH * 4);
            SetTextColor(dc, RGB(255, 255, 255));
            for (int i = 0; i < 2; i++) {
                SIZE sz; GetTextExtentPoint32W(dc, name[i], lstrlenW(name[i]), &sz);
                const int x = (MS_TW - sz.cx) / 2 + 16, y = 16 + i * 56;
                for (int oy = -3; oy <= 3; oy++) for (int ox = -3; ox <= 3; ox++) {
                    if (pass == 1 && (ox || oy)) continue;
                    TextOutW(dc, x + ox, y + oy, name[i], lstrlenW(name[i]));
                    if (i == sel) TextOutW(dc, x - 36 + ox, y + oy, L"\x25BA", 1);   /* the arrow */
                }
            }
            GdiFlush();
            for (int y = 0; y < MS_TH; y++) for (int x = 0; x < MS_TW; x++) {
                const DWORD a = bits[y * MS_TW + x] & 0xFF;
                const DWORD rgb = (y < MS_TH / 2) == (sel == 0) ? 0xFFE040 : 0xFFFFFF;   /* highlighted line in yellow */
                if (!a) continue;
                if (pass == 0) px[y * pitch + x] = a << 24;
                else {
                    const DWORD r = ((rgb >> 16) & 255) * a / 255, g = ((rgb >> 8) & 255) * a / 255, b = (rgb & 255) * a / 255;
                    px[y * pitch + x] = (px[y * pitch + x] & 0xFF000000u) | (a == 255 ? 0xFF000000u : 0) | (r << 16) | (g << 8) | b;
                }
            }
        }
    }
    if (font) DeleteObject(font);
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
}

typedef struct { float x, y, z, rhw, u, v; } MSVERT;

static void ms_quad(IDirect3DDevice8 *dev, IDirect3DTexture8 *tex, float w, float cy);

static void ms_draw(IDirect3DDevice8 *dev)
{
    static const WCHAR *const name[2] = { L"ORIGINAL ARCADE", L"DRAMATIC CHANGE MODE" };
    D3DLOCKED_RECT lr;
    if (g_msfail) return;
    if (!g_mstex) {
        if (FAILED(IDirect3DDevice8_CreateTexture(dev, MS_TW, MS_TH, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_mstex))) {
            g_msfail = 1; logf_("mode select: no texture\n"); return;
        }
        g_msdrawn = -1;
    }
    if (g_msdrawn != g_mssel && SUCCEEDED(IDirect3DTexture8_LockRect(g_mstex, 0, &lr, NULL, 0))) {
        ms_fill((DWORD *)lr.pBits, lr.Pitch / 4, g_mssel, name);
        IDirect3DTexture8_UnlockRect(g_mstex, 0);
        g_msdrawn = g_mssel;
    }
    ms_quad(dev, g_mstex, 400.0f, 320.0f);
}

static void ms_quad(IDirect3DDevice8 *dev, IDirect3DTexture8 *tex, float w, float cy)
{
    DWORD block = 0;
    if (FAILED(IDirect3DDevice8_CreateStateBlock(dev, D3DSBT_ALL, &block))) return;
    /* The game draws its upright 480x640 picture on its side in the 640x480 frame: upright (X, Y) is frame (640 - Y, X). */
    const float h = w * MS_TH / MS_TW, cx = 240.0f;
    const float X0 = cx - w / 2, X1 = cx + w / 2, Y0 = cy - h / 2, Y1 = cy + h / 2;
    const MSVERT q[4] = {
        { 640.0f - Y0 - 0.5f, X0 - 0.5f, 0, 1, 0, 0 }, { 640.0f - Y0 - 0.5f, X1 - 0.5f, 0, 1, 1, 0 },
        { 640.0f - Y1 - 0.5f, X0 - 0.5f, 0, 1, 0, 1 }, { 640.0f - Y1 - 0.5f, X1 - 0.5f, 0, 1, 1, 1 } };
    if (SUCCEEDED(IDirect3DDevice8_BeginScene(dev))) {
        IDirect3DDevice8_SetVertexShader(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
        IDirect3DDevice8_SetPixelShader(dev, 0);
        IDirect3DDevice8_SetTexture(dev, 0, (IDirect3DBaseTexture8 *)tex);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_TEXCOORDINDEX, 0);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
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
        IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(MSVERT));
        IDirect3DDevice8_EndScene(dev);
    }
    IDirect3DDevice8_ApplyStateBlock(dev, block);
    IDirect3DDevice8_DeleteStateBlock(dev, block);
}

/* Dramatic Change Mode: the partner pick and the character swap.
 * Characters are 0..9 in the game's own order. */
static volatile DWORD g_partner_bit;               /* ORed into the game's dialogue lookup */

typedef void (__attribute__((thiscall)) *create_player_fn)(void *mgr, int player, int sel, int a3, int a4);
typedef void (__attribute__((thiscall)) *set_state_fn)(void *obj, int what, int arg);
static create_player_fn g_create_orig;

/* every ship the game creates passes here: 0x421EDD is the character select preview, anything else
 * from the game is past it */
static void __attribute__((thiscall)) h_create(void *mgr, int player, int sel, int a3, int a4) {
    DWORD from = (DWORD)__builtin_return_address(0);
    if (player == 0 && from < 0x600000) {          /* not our own swap call */
        g_insel = from == 0x421EDD;
        if (g_insel) g_home = sel / 2;
    } else if (player == 1 && from == 0x421EDD && (g_pick == 2 || g_pick == 3)) {
        g_partner = sel / 2;                        /* player 2's cursor is the second pick */
    }
    g_create_orig(mgr, player, sel, a3, a4);
}

/* code cave in the dialogue selector (0x48EEFA): edi holds one bit per playing character;
 * with a single player, add the partner's bit so the game picks the pair's dialogue */
static void hook_dialogue(void) {
    static int done;
    static const BYTE head[12] = { 0x33, 0xD2, 0xB8, 0x01, 0, 0, 0, 0xB9, 0x48, 0xAA, 0x62, 0x00 };
    BYTE *f = (BYTE *)0x48EEFA, *c;
    DWORD old;
    int n = 0;
    if (done || memcmp(f, head, sizeof head)) return;
    c = (BYTE *)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!c) return;
    static const BYTE one[] = { 0x85, 0xFF, 0x74, 0x0F,      /* test edi,edi; jz skip */
                                0x8D, 0x47, 0xFF,            /* lea eax,[edi-1] */
                                0x85, 0xC7, 0x75, 0x08,      /* test edi,eax; jnz skip (2 players) */
                                0x0B, 0x3D };                /* or edi,[g_partner_bit] */
    memcpy(c, one, sizeof one); n = sizeof one;
    *(DWORD *)(c + n) = (DWORD)&g_partner_bit; n += 4;
    c[n++] = 0x90; c[n++] = 0x90;                            /* skip: */
    memcpy(c + n, head, sizeof head); n += sizeof head;
    c[n] = 0xE9; *(DWORD *)(c + n + 1) = (DWORD)((f + 12) - (c + n + 5));
    if (!VirtualProtect(f, 12, PAGE_EXECUTE_READWRITE, &old)) return;
    memset(f, 0x90, 12);
    f[0] = 0xE9; *(DWORD *)(f + 1) = (DWORD)(c - (f + 5));
    VirtualProtect(f, 12, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, 12);
    done = 1;
}

static void hook_create(void) {
    static const BYTE head[6] = { 0x83, 0xEC, 0x50, 0x53, 0x55, 0x56 };
    BYTE *f = (BYTE *)0x49BF50, *tr;
    DWORD old;
    if (g_create_orig || memcmp(f, head, 6)) return;
    tr = (BYTE *)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) return;
    memcpy(tr, head, 6);
    tr[6] = 0xE9; *(DWORD *)(tr + 7) = (DWORD)((f + 6) - (tr + 11));
    g_create_orig = (create_player_fn)tr;
    if (!VirtualProtect(f, 6, PAGE_EXECUTE_READWRITE, &old)) return;
    f[0] = 0xE9; *(DWORD *)(f + 1) = (DWORD)((BYTE *)h_create - (f + 5)); f[5] = 0x90;
    VirtualProtect(f, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, 6);
}

/* Homing objects (0x4AF830, 0x4AFBE6) keep a pointer to the ship they fly to. A swap destroys that
 * ship, and the next call through the old pointer crashes. Both readers now look up the current ship
 * of the stored player index ([obj+0x6C]) instead of using the stored pointer ([obj+0x68]). */
static void code_cave(DWORD at, int len, const BYTE *head, const BYTE *code, int n, DWORD back) {
    BYTE *f = (BYTE *)at, *c;
    DWORD old;
    if (memcmp(f, head, len)) return;
    c = (BYTE *)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!c) return;
    memcpy(c, code, n);
    if (back) { c[n] = 0xE9; *(DWORD *)(c + n + 1) = (DWORD)((BYTE *)back - (c + n + 5)); }
    if (!VirtualProtect(f, len, PAGE_EXECUTE_READWRITE, &old)) return;
    memset(f, 0x90, len);
    f[0] = 0xE9; *(DWORD *)(f + 1) = (DWORD)(c - (f + 5));
    VirtualProtect(f, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, len);
}

static void hook_homing(void) {
    static int done;
    static const BYTE head1[5] = { 0x8B, 0x46, 0x68, 0x5E, 0xC3 };          /* mov eax,[esi+68]; pop esi; ret */
    static const BYTE code1[] = { 0x8B, 0x46, 0x6C,                          /* mov eax,[esi+6C] */
                                  0x8B, 0x04, 0x85, 0x08, 0xC6, 0x6D, 0x00,  /* mov eax,[eax*4+6DC608] */
                                  0x5E, 0xC3 };
    /* test al,al; jne; xor ecx,ecx; jmp; mov ecx,[esi+68]; mov eax,[esi+50] */
    static const BYTE head2[14] = { 0x84, 0xC0, 0x75, 0x04, 0x33, 0xC9, 0xEB, 0x03, 0x8B, 0x4E, 0x68, 0x8B, 0x46, 0x50 };
    static const BYTE code2[] = { 0x84, 0xC0, 0x74, 0x0C,                    /* test al,al; jz none */
                                  0x8B, 0x4E, 0x6C,                          /* mov ecx,[esi+6C] */
                                  0x8B, 0x0C, 0x8D, 0x08, 0xC6, 0x6D, 0x00,  /* mov ecx,[ecx*4+6DC608] */
                                  0xEB, 0x02, 0x33, 0xC9,                    /* jmp on; none: xor ecx,ecx */
                                  0x8B, 0x46, 0x50 };                        /* on: mov eax,[esi+50] */
    if (done) return;
    done = 1;
    code_cave(0x4AF849, sizeof head1, head1, code1, sizeof code1, 0);
    code_cave(0x4AFBF4, sizeof head2, head2, code2, sizeof code2, 0x4AFC02);
    logf_("swap: homing fix installed\n");
}

/* The second pick uses the game's own two-player character select, which is laid out like the Xbox
 * 360's Dramatic Change screen. When player 1 confirms a form, that press is held back, player 2 is
 * joined with a free coin, the press is then delivered, and player 1's pad drives player 2's cursor.
 * Once character select is over, player 2 is removed again (dc_tick). Runs once per input poll. */
static void dc_filter(unsigned *p0, unsigned *p1) {
    static unsigned prev;
    static DWORD since;
    static int released;
    const unsigned A = 1u << IN_B1, B = 1u << IN_B2;
    const unsigned in = *p0, edge = in & ~prev;
    prev = in;
    if (g_pick == 4) return;
    if (!ms_patched() || *MS_CHOICE != 1 || g_home < 0) { g_pick = 0; return; }
    if (!g_insel) { g_pick = g_pick >= 2 ? 4 : 0; return; }
    if (g_pick == 0) {
        if ((edge & A) && *(int *)(0x714DF8 + 0xCC) == -1) g_pick = 1;   /* not with a real player 2 */
    } else if (g_pick == 1) {
        if (edge & B) g_pick = 0;
        else if (edge & A) {
            g_coins[1]++;
            since = GetTickCount(); g_pick = 2;
            *p0 = 0;
            logf_("pick: first %d, joining player 2\n", g_home);
        }
    } else if (g_pick == 2) {
        const DWORD ms = GetTickCount() - since;
        *p0 = 0;
        if (ms >= 300 && ms < 500)   *p1 |= 1u << IN_START;
        if (ms >= 1200 && ms < 1400) *p0 = A;       /* player 1's form confirm, delivered now */
        if (ms >= 1600) { g_pick = 3; released = 0; }
    } else {                                        /* 3: player 1's pad is player 2's */
        if (!in) released = 1;
        *p1 = released ? in & ~((1u << IN_START) | (1u << IN_COIN)) : 0;
        *p0 = in & ((1u << IN_COIN) | (1u << IN_SERVICE) | (1u << IN_TEST));
    }
}

/* button 5 in play: swap player 1's ship with the game's own
 * create routine (destroy, create, set up), then switch it on as the continue path does */
/* the ship's position: the translation row of its model matrix */
static float *ship_pos(BYTE *obj) {
    typedef BYTE *(__attribute__((thiscall)) *get_fn)(void *);
    BYTE *node = ((get_fn)(*(void ***)obj)[0x38 / 4])(obj);
    if (!node) return NULL;
    BYTE *m = ((get_fn)(*(void ***)node)[0x70 / 4])(node);
    return m ? (float *)(m + 0x30) : NULL;
}

static float g_hold[3];             /* where a swapped-in ship is held */
static int g_holding;               /* frames left of holding it there */
typedef int (__attribute__((thiscall)) *ship_update_fn)(void *ship, int arg);

/* The fly-in moves the ship in its update and the game draws straight after, so the position has
 * to be put back here; writing it at Present is too late and shows as a warp. */
static int __attribute__((thiscall)) h_ship_update(void *ship, int arg) {
    const int r = ((ship_update_fn)0x4B86D0)(ship, arg);
    if (g_holding && ship == *(void **)0x6DC608) {
        float *at = ship_pos(ship);
        if (at) memcpy(at, g_hold, sizeof g_hold);
    }
    return r;
}

static void hook_ship_update(void) {
    static const DWORD slot[11] = { 0x62D06C, 0x62D18C, 0x62D2B4, 0x62D3DC, 0x62D504, 0x62D62C,
                                    0x62D754, 0x62D87C, 0x62D9A4, 0x62DACC, 0x62DBF4 };
    static int done;
    if (done) return;
    done = 1;
    for (int i = 0; i < 11; i++) {
        DWORD old;
        if (*(DWORD *)slot[i] != 0x4B86D0) continue;
        VirtualProtect((void *)slot[i], 4, PAGE_EXECUTE_READWRITE, &old);
        *(void **)slot[i] = (void *)h_ship_update;
        VirtualProtect((void *)slot[i], 4, old, &old);
    }
}

static void dc_tick(void) {
    static int restore;              /* frames until the old position is written back */
    static int collect;              /* frames left of pulling every coin to the ship */
    static unsigned prev;
    unsigned now = g_menu_in & (1u << IN_B5), edge = now & ~prev;
    prev = now;
    if (!ms_patched()) return;
    if (g_fx && *(BYTE **)0x6DC608 && !restore) {      /* follow the ship */
        float *at = ship_pos(*(BYTE **)0x6DC608);
        if (at) memcpy(g_fxpos, at, sizeof g_fxpos);
    }
    if (collect && *(BYTE **)0x6DC608) {
        typedef BYTE *(__attribute__((thiscall)) *next_fn)(void *);
        void *list = (void *)0x704AD8;                    /* the live coins */
        int n = 0;
        collect--;
        for (BYTE *o = ((next_fn)(*(void ***)list)[0])(list); o && n < 2048; o = ((next_fn)(*(void ***)o)[2])(o), n++) {
            const int state = *(int *)(o + 0x48);
            if (state == 1 || state == 2 || state == 4) continue;   /* already on the way to a player */
            if (*(float *)(o + 0x60) < 0.0f) continue;             /* still popping out: not collectable yet */
            *(int *)(o + 0x48) = 2;                                /* fly to the player, as when picked up */
            *(BYTE **)(o + 0x68) = *(BYTE **)0x6DC608;
            *(int *)(o + 0x6C) = 0;
        }
    }
    if (g_holding) g_holding--;
    if (restore && --restore == 0) {
        BYTE *ship = *(BYTE **)0x6DC608;
        if (ship) {                /* the entry barrier lasts 4 s; a swap gets 2 s in all */
            typedef void (__attribute__((thiscall)) *barrier_fn)(void *ship, int a, int frames);
            ((barrier_fn)0x4BEF80)(ship, 0, 120 - 12);
        }
    }
    hook_create(); hook_dialogue(); hook_homing(); hook_ship_update();
    if (g_sheet && g_pick != 2 && g_pick != 3) marker_restore();
    if (g_pick == 4) {             /* character select is over: the borrowed player 2 leaves */
        typedef void (__attribute__((thiscall)) *remove_player_fn)(void *mgr, int player);
        ((remove_player_fn)0x48F500)((void *)0x714DF8, 1);
        g_pick = 0;
        logf_("pick: second %d, player 2 removed\n", g_partner);
    }
    if (*MS_CHOICE != 1) { g_partner_bit = 0; return; }
    if (g_home >= 0) {
        if (g_partner < 0) g_partner = (g_home + 1) % 10;
        if (!g_insel && g_partner == g_home) g_partner = (g_partner + 1) % 10;
        g_partner_bit = 1u << g_partner;
    }
    if (!edge || g_insel || g_home < 0) return;
    BYTE *obj = *(BYTE **)0x6DC608;
    if (!obj || *(int *)(obj + 0xF0) != 3) return;   /* only in normal play: not while hit or arriving */
    static DWORD swapped;
    if (swapped && GetTickCount() - swapped < 5000) return;   /* 5 s cooldown */
    swapped = GetTickCount();
    int sel = *(int *)(obj + 0xE4), a3 = *(int *)(obj + 0xE8), chr = sel / 2;
    int next = chr == g_home ? g_partner : g_home;
    logf_("swap: %d -> %d\n", chr, next);
    if (*(DWORD *)0x6FC058 == 0x62E76C) {      /* every enemy shot becomes a coin */
        typedef BYTE *(__attribute__((thiscall)) *next_fn)(void *);
        typedef struct { float x, y, z, w; } vec4;
        typedef void *(__attribute__((thiscall)) *coin_fn)(void *coins, vec4 at, int owner, int kind);
        typedef void (__attribute__((thiscall)) *cancel_fn)(void *shots, int effect);
        void *list = (void *)(0x6FC058 + 0x84);             /* the live shots */
        int n = 0;
        for (BYTE *o = ((next_fn)(*(void ***)list)[0])(list); o && n < 2048; o = ((next_fn)(*(void ***)o)[2])(o), n++) {
            const vec4 at = { *(float *)(o + 0x14), *(float *)(o + 0x18), 0, 0 };
            ((coin_fn)0x4B01F0)((void *)0x702EF0, at, 0, 3);    /* 3: the scattering coin enemies drop */
        }
        ((cancel_fn)0x48A990)((void *)0x6FC058, 1);        /* the game's own cancel removes the shots */
        logf_("swap: %d shots to coins\n", n);
        collect = 90;                                      /* and all coins are collected, once they have popped out */
    }
    float *pos = ship_pos(obj);
    const int have = pos != NULL;
    if (have) memcpy(g_hold, pos, sizeof g_hold);
    const int life = *(int *)(obj + 0xF4);                /* a new ship starts with full life */
    const int bombs = *(int *)(obj + 0xF8);               /* and the starting number of bombs */
    ((create_player_fn)0x49BF50)((void *)0x714DF8, 0, next * 2 + (sel & 1), next * 2 + (a3 & 1), next);
    obj = *(BYTE **)0x6DC608;
    if (obj) {
        set_state_fn set = (set_state_fn)(*(void ***)obj)[0x34 / 4];
        set(obj, 1, 0);
        set(obj, 2, 0);
        *(int *)(obj + 0xF4) = life;
        *(int *)(obj + 0xF8) = bombs;
        /* The new ship flies in as at the start of a stage. Jump near the end of that (it is made
         * visible at t = 25 and takes control at the end) and hold it where the old one was. */
        float *times = *(float **)(obj + 0x5A0 + 0x10);
        if (times) { times[1] = 30.0f; *(float *)(obj + 0x5A0 + 0x1C) = 24.0f; }
        if (have) {
            memcpy(g_fxpos, g_hold, sizeof g_hold);
            g_fx = FX_FRAMES; g_fxseen = g_fxhits = 0;
            g_holding = 12;
            restore = 12;          /* shorten the barrier once the fly-in has ended */
        }
    }
}


static void fx_sparkles(IDirect3DDevice8 *dev)
{
    static SLVERT v[80 * 6];
    DWORD block;
    int n = 0;
    if (!g_fx) return;
    const int age = FX_FRAMES - g_fx;
    if (--g_fx == 0) logf_("swap: effect done, %d ship draws whitened\n", g_fxhits);
    if (!g_fxseen) return;
    const float ux = g_fxup[0], uy = g_fxup[1], rx = -uy, ry = ux;
    for (int i = 0; i < 80; i++) {
        const unsigned h = (unsigned)(i + 1) * 2654435761u;
        const float side = (float)((h >> 8) % 45) - 22.0f, start = (float)((h >> 16) % 60) - 30.0f;
        const float speed = 1.0f + (float)((h >> 24) % 60) / 10.0f;
        const float up = start + speed * age, size = (2.0f + (float)(h % 3)) * g_fx / FX_FRAMES;
        const float x = g_fxat[0] + rx * side + ux * up, y = g_fxat[1] + ry * side + uy * up;
        const DWORD col = D3DCOLOR_ARGB(255 * g_fx / FX_FRAMES, 255, 255, 255);
        const float q[6][2] = { { 0, -size }, { size, 0 }, { 0, size }, { 0, -size }, { 0, size }, { -size, 0 } };
        for (int k = 0; k < 6; k++, n++) {
            v[n].x = x + q[k][0]; v[n].y = y + q[k][1]; v[n].z = 0; v[n].rhw = 1; v[n].color = col;
        }
    }
    if (FAILED(IDirect3DDevice8_CreateStateBlock(dev, D3DSBT_ALL, &block))) return;
    if (SUCCEEDED(IDirect3DDevice8_BeginScene(dev))) {
        IDirect3DDevice8_SetPixelShader(dev, 0);
        IDirect3DDevice8_SetVertexShader(dev, SL_FVF);
        IDirect3DDevice8_SetTexture(dev, 0, NULL);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        IDirect3DDevice8_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, (UINT)n / 3, v, sizeof v[0]);
        IDirect3DDevice8_EndScene(dev);
    }
    IDirect3DDevice8_ApplyStateBlock(dev, block);
    IDirect3DDevice8_DeleteStateBlock(dev, block);
}

static void menu_overlay(IDirect3DDevice8 *dev)
{
    static unsigned prev;
    static int was;
    static DWORD last;
    if (!ms_patched()) return;
    const DWORD now = GetTickCount();
    if (*MS_FLAG) { *MS_FLAG = 0; last = now; }
    const int active = last && now - last < 700;          /* the prompt blinks: hold the menu between blinks */
    const unsigned in = g_menu_in, edge = in & ~prev;
    prev = in;
    if (active && !was) { g_mssel = 0; logf_("mode select: shown\n"); }
    if (!active && was) logf_("mode select: gone, choice %d\n", g_mssel);
    was = active;
    if (!active) return;
    if (edge & (1u << IN_UP))   g_mssel = 0;
    if (edge & (1u << IN_DOWN)) g_mssel = 1;
    *MS_CHOICE = (DWORD)g_mssel;
    ms_draw(dev);
}

static HRESULT STDMETHODCALLTYPE hPresent(IDirect3DDevice8 *dev, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *rgn)
{
    fx_sparkles(dev);
    menu_overlay(dev);
    dc_tick();                                                      // into the game's frame, so it turns with it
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
    if (SUCCEEDED(hr) && *out && !oPresent) {
        oPresent = (Present_t)(*out)->lpVtbl->Present;
        patch_ptr((void **)&(*out)->lpVtbl->Present, (void *)hPresent);
        oSetTexture = (SetTexture_t)(*out)->lpVtbl->SetTexture;
        patch_ptr((void **)&(*out)->lpVtbl->SetTexture, (void *)hSetTexture);
#define HOOK_DRAW(name, type, orig, mine) orig = (type)(*out)->lpVtbl->name; patch_ptr((void **)&(*out)->lpVtbl->name, (void *)mine)
        HOOK_DRAW(DrawPrimitive, Draw_t, oDraw, hDraw);
        HOOK_DRAW(DrawIndexedPrimitive, DrawIdx_t, oDrawIdx, hDrawIdx);
        HOOK_DRAW(DrawPrimitiveUP, DrawUP_t, oDrawUP, hDrawUP);
        HOOK_DRAW(DrawIndexedPrimitiveUP, DrawIdxUP_t, oDrawIdxUP, hDrawIdxUP);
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
    g_smooth   = ini_int("Video", "Smoothing", 0) != 0;
    g_winscale = ini_int("Video", "WindowScale", 1);
    g_rot      = ini_int("Video", "TateMode", 1) ? 0 : 90;
    g_sync     = ini_int("Video", "SyncFrames", 1);
    g_fps      = ini_int("Video", "FrameRate", 60);
    g_bufs     = ini_int("Video", "BackBuffers", 1);
    if (g_bufs < 0) g_bufs = 0;
    if (g_rot != 90 && g_rot != 180 && g_rot != 270) g_rot = 0;
    g_keep     = ini_int("Video", "KeepAspect", 1) != 0;
    g_exclusive = !g_windowed && ini_int("Video", "Exclusive", 0) != 0;
    if (g_rot) g_exclusive = 0;          /* exclusive fullscreen cannot turn the picture, so TateMode=0 wins */
    if (g_exclusive) g_keep = 0;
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
