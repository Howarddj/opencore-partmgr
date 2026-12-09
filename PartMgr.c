/*
 * PartMgr.efi - a small GParted-style partition manager that runs inside OpenCore (Misc -> Tools).
 *
 * Shows every disk the firmware can see with a layout bar and a partition list (file system, label, size,
 * used, type), and edits GPT partition tables: new, delete, resize, change type, rename, format FAT32,
 * create a new GPT. Like GParted, edits are queued and only written when you Apply; U undoes the last one.
 * Shrinking is only allowed down to the size of the file system on the partition, so shrink the file system
 * from its own OS first (diskutil apfs resizeContainer, resize2fs, Windows Disk Management, ...).
 * The partition OpenCore was started from is protected. MBR disks are shown read-only.
 *
 * Build: make (gnu-efi). License: MIT.
 */
#include <efi.h>
#include <efilib.h>
#include "fs.h"
#include "ui.h"

#define VERSION L"1.5"
#define MAXDISK 16
#define MAXOPS  48
#define MAXROWS 300
#define MIB     (1024ULL * 1024ULL)
#define ERR(x) EFI_ERROR((x))

/* ---------------------------------------------------------------- on-disk structures */
#pragma pack(1)
typedef struct {
    UINT64 Sig; UINT32 Rev, HSize, HCrc, Rsv;
    UINT64 My, Alt, First, Last; EFI_GUID DiskGuid;
    UINT64 EntLba; UINT32 NEnt, ESz, ECrc;
} GPTH;
typedef struct { EFI_GUID Type, Uniq; UINT64 Start, End, Attr; CHAR16 Name[36]; } GPTE;
#pragma pack()
#define GPT_SIG 0x5452415020494645ULL   /* "EFI PART" */

/* ---------------------------------------------------------------- protocols gnu-efi lacks */
static EFI_GUID gRngGuid = { 0x3152bca5, 0xeade, 0x433d, { 0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44 } };
typedef struct _RNG RNG;
struct _RNG {
    EFI_STATUS (EFIAPI *GetInfo)(RNG *, UINTN *, EFI_GUID *);
    EFI_STATUS (EFIAPI *GetRNG)(RNG *, EFI_GUID *, UINTN, UINT8 *);
};
static EFI_GUID gDiskInfoGuid = { 0xd432a67f, 0x14dc, 0x484b, { 0xb3, 0xbb, 0x3f, 0x02, 0x91, 0x84, 0x93, 0x27 } };
typedef struct _DINFO DINFO;
struct _DINFO {
    EFI_GUID Interface;
    EFI_STATUS (EFIAPI *Inquiry)(DINFO *, VOID *, UINT32 *);
    EFI_STATUS (EFIAPI *Identify)(DINFO *, VOID *, UINT32 *);
};

/* ---------------------------------------------------------------- partition types */
typedef struct { EFI_GUID G; CHAR16 *Name, *Tag; } PTYPE;
#define APPLEG(a) { a, 0x0000, 0x11AA, { 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC } }
static PTYPE Types[] = {
    { { 0xC12A7328, 0xF81F, 0x11D2, { 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B } }, L"EFI System", L"esp" },
    { { 0xEBD0A0A2, 0xB9E5, 0x4433, { 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 } }, L"Microsoft basic data", L"msftdata" },
    { { 0x0FC63DAF, 0x8483, 0x4772, { 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 } }, L"Linux filesystem", L"linux" },
    { { 0x0657FD6D, 0xA4AB, 0x43C4, { 0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F } }, L"Linux swap", L"swap" },
    { APPLEG(0x7C3457EF), L"Apple APFS", L"apfs" },
    { APPLEG(0x48465300), L"Apple HFS+", L"hfs+" },
    { { 0xE3C9E316, 0x0B5C, 0x4DB8, { 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE } }, L"Microsoft reserved", L"msftres" },
    { { 0xDE94BBA4, 0x06D1, 0x4D40, { 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC } }, L"Windows recovery", L"msrecovery" },
    { { 0x4F68BCE3, 0xE8CD, 0x4DB1, { 0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09 } }, L"Linux root (x86-64)", L"linux-root" },
    { { 0x933AC7E1, 0x2EB4, 0x4F13, { 0xB8, 0x44, 0x0E, 0x14, 0xE2, 0xAE, 0xF9, 0x15 } }, L"Linux /home", L"linux-home" },
    { { 0xBC13C2FF, 0x59E6, 0x4262, { 0xA3, 0x52, 0xB2, 0x75, 0xFD, 0x6F, 0x71, 0x72 } }, L"Linux extended boot", L"xbootldr" },
    { { 0xE6D6D379, 0xF507, 0x44C2, { 0xA2, 0x3C, 0x23, 0x8F, 0x2A, 0x3D, 0xF9, 0x28 } }, L"Linux LVM", L"lvm" },
    { { 0xCA7D7CCB, 0x63ED, 0x4C53, { 0x86, 0x1C, 0x17, 0x42, 0x53, 0x60, 0x59, 0xCC } }, L"Linux LUKS", L"luks" },
    { APPLEG(0x426F6F74), L"Apple boot (Recovery HD)", L"apple-boot" },
    { { 0x21686148, 0x6449, 0x6E6F, { 0x74, 0x4E, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49 } }, L"BIOS boot", L"bios_grub" },
};
#define NTYPES (sizeof(Types) / sizeof(Types[0]))
#define T_ESP 0
#define T_MSDATA 1

/* ---------------------------------------------------------------- state */
typedef struct { CHAR16 Fs[12]; CHAR16 Label[40]; UINT64 FsBytes, Used; } FSI;   /* Used/FsBytes 0 = unknown */
typedef struct { UINT8 Flags; CHAR8 Label[12]; } ENTX;
#define X_WIPE  1      /* new partition: clear old signatures on Apply */
#define X_FAT32 2      /* format FAT32 on Apply */
#define X_FSRESIZE 4   /* resize the file system with the partition on Apply */
#define MAXMOVE 32
typedef struct { UINT8 *Ent; ENTX *X; GPTH Hdr; UINT8 Kind; BOOLEAN Repair, NewTable; } SNAP;
enum { K_NONE, K_GPT, K_MBR, K_BADGPT };

typedef struct {
    EFI_HANDLE H; EFI_BLOCK_IO *Bio; EFI_DISK_IO *Dio; UINT32 Mid;
    UINT32 Bs; UINT64 NBlk; BOOLEAN Ro, BootDisk; UINT8 Bus;   /* DK_* */
    CHAR16 Name[64], Status[96];
    UINT8 Kind; BOOLEAN Repair, NewTable;
    GPTH Hdr; UINT8 *Ent; UINT32 NEnt, ESz; ENTX *X;
    /* what was on disk at load time (for file-system detection) */
    UINT32 On; EFI_GUID *OUniq; UINT64 *OStart, *OEnd; FSI *OInfo;
    UINT64 MS[4], ME[4]; UINT8 MT[4]; FSI MInfo[4];
    SNAP Undo[MAXOPS]; CHAR16 *Op[MAXOPS]; UINT32 NOps;
} DISK;

typedef struct { UINT8 Free; UINT32 Slot; UINT64 S, E; } ROW;

static DISK *Disks;
static UINT32 NDisks, Cur;
static ROW Rows[MAXROWS];
static UINT32 NRows, Sel, Top;
static UINTN W = 80, H = 25;
static EFI_GUID BootGuid[8]; static UINT32 NBoot;   /* partitions holding OpenCore: protected */
static CHAR16 Msg[160];
static BOOLEAN Gfx;          /* the graphical UI is in use */
static VIEW *Vw;
typedef struct { EFI_GUID G; UINT64 Size, Free; CHAR16 Label[40]; } VOLI;
static VOLI Vols[64]; static UINT32 NVols;

#define ATTR(f, b) ((f) | ((b) << 4))
#define A_NORM   ATTR(EFI_LIGHTGRAY, EFI_BLACK)
#define A_TITLE  ATTR(EFI_WHITE, EFI_BLUE)
#define A_SEL    ATTR(EFI_BLACK, EFI_CYAN)
#define A_HEAD   ATTR(EFI_YELLOW, EFI_BLACK)
#define A_KEYS   ATTR(EFI_BLACK, EFI_LIGHTGRAY)
#define A_BOX    ATTR(EFI_WHITE, EFI_BLUE)
#define A_WARN   ATTR(EFI_YELLOW, EFI_RED)
#define A_FIELD  ATTR(EFI_BLACK, EFI_LIGHTGRAY)

/* ---------------------------------------------------------------- small helpers */
static GPTE *E(DISK *d, UINT32 i) { return (GPTE *)(d->Ent + (UINTN)i * d->ESz); }
static BOOLEAN GuidZero(EFI_GUID *g) { UINT8 *p = (UINT8 *)g; for (int i = 0; i < 16; i++) if (p[i]) return FALSE; return TRUE; }
static BOOLEAN GuidEq(EFI_GUID *a, EFI_GUID *b) { return CompareMem(a, b, 16) == 0; }
static BOOLEAN Used(DISK *d, UINT32 i) { return !GuidZero(&E(d, i)->Type); }
static UINT64 AlignB(DISK *d) { UINT64 a = MIB / d->Bs; return a ? a : 1; }
static UINT64 Up(UINT64 v, UINT64 a) { return (v + a - 1) / a * a; }
static int TypeIdx(EFI_GUID *g) { for (UINTN i = 0; i < NTYPES; i++) if (GuidEq(g, &Types[i].G)) return (int)i; return -1; }
static UINT16 Le16(UINT8 *p) { return p[0] | (p[1] << 8); }
static UINT32 Le32(UINT8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((UINT32)p[3] << 24); }
static UINT64 Le64(UINT8 *p) { return Le32(p) | ((UINT64)Le32(p + 4) << 32); }
static UINT32 Be32(UINT8 *p) { return ((UINT32)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static UINT64 Be64(UINT8 *p) { return ((UINT64)Be32(p) << 32) | Be32(p + 4); }
static VOID P16(UINT8 *p, UINT16 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); }
static VOID P32(UINT8 *p, UINT32 v) { P16(p, (UINT16)v); P16(p + 2, (UINT16)(v >> 16)); }

static VOID GuidStr(EFI_GUID *g, CHAR16 *o) {
    SPrint(o, 80, L"%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1],
           g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    for (; *o; o++) if (*o >= 'a' && *o <= 'f') *o -= 32;
}
static VOID *Dup(UINTN n, VOID *src) { VOID *p = AllocatePool(n); if (p) CopyMem(p, src, n); return p; }
static UINT32 Crc(VOID *p, UINTN n) { UINT32 c = 0; BS->CalculateCrc32(p, n, &c); return c; }

static UINT64 Rnd64(VOID) {
    static UINT64 s; static RNG *rng; static BOOLEAN tried;
    UINT64 v = 0;
    if (!tried) { tried = TRUE; BS->LocateProtocol(&gRngGuid, NULL, (VOID **)&rng); }
    if (rng && !EFI_ERROR(rng->GetRNG(rng, NULL, 8, (UINT8 *)&v)) && v) return v;
    UINT32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    s ^= ((UINT64)hi << 32 | lo) + 0x9E3779B97F4A7C15ULL;
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;
    return s;
}
static VOID NewGuid(EFI_GUID *g) {
    UINT64 a = Rnd64(), b = Rnd64(); CopyMem(g, &a, 8); CopyMem((UINT8 *)g + 8, &b, 8);
    g->Data3 = (g->Data3 & 0x0FFF) | 0x4000; g->Data4[0] = (g->Data4[0] & 0x3F) | 0x80;
}

static EFI_STATUS Rd(DISK *d, UINT64 off, UINTN n, VOID *buf) { return d->Dio->ReadDisk(d->Dio, d->Mid, off, n, buf); }
static EFI_STATUS Wr(DISK *d, UINT64 off, UINTN n, VOID *buf) { return d->Dio->WriteDisk(d->Dio, d->Mid, off, n, buf); }

/* human-readable size, one decimal: "931.5 GiB" */
static VOID Hum(UINT64 b, CHAR16 *out) {
    static CHAR16 *u[] = { L"B", L"KiB", L"MiB", L"GiB", L"TiB", L"PiB" };
    UINTN i = 0; UINT64 div = 1;
    while (i < 5 && b >= div * 1024) { div *= 1024; i++; }
    if (i == 0) { SPrint(out, 64, L"%ld B", b); return; }
    UINT64 t = (b * 10 + div / 2) / div;  /* tenths; b*10 can't overflow below 1.8 EB */
    SPrint(out, 64, L"%ld.%ld %s", t / 10, t % 10, u[i]);
}

/* parse "500M", "1.5G", "2T", "100%", "max", plain number = MiB. Returns bytes, 0 on error */
static UINT64 ParseSize(CHAR16 *s, UINT64 max) {
    while (*s == ' ') s++;
    if (!StrCmp(s, L"max") || !StrCmp(s, L"MAX") || !*s) return max;
    UINT64 ip = 0, fp = 0, fd = 1; BOOLEAN dig = FALSE;
    while (*s >= '0' && *s <= '9') { ip = ip * 10 + (*s++ - '0'); dig = TRUE; }
    if (*s == '.') { s++; while (*s >= '0' && *s <= '9') { if (fd < 1000) { fp = fp * 10 + (*s - '0'); fd *= 10; } s++; dig = TRUE; } }
    if (!dig) return 0;
    while (*s == ' ') s++;
    UINT64 m;
    switch (*s) {
    case '%': if (ip > 100 || (ip == 100 && fp)) return 0; if (ip == 100) return max; return max / 100 * ip + max / 100 * fp / fd;
    case 'k': case 'K': m = 1024; break;
    case 0: case 'm': case 'M': m = MIB; break;
    case 'g': case 'G': m = MIB * 1024; break;
    case 't': case 'T': m = MIB * 1024 * 1024; break;
    default: return 0;
    }
    return ip * m + fp * m / fd;
}

/* ---------------------------------------------------------------- screen */
static VOID At(UINTN x, UINTN y, UINTN attr, CHAR16 *s, UINTN w) {   /* print s padded/cut to w columns */
    CHAR16 buf[512]; UINTN i = 0;
    if (y >= H || x >= W) return;
    if (x + w > W) w = W - x;
    if (y == H - 1 && x + w >= W) w = W - x - 1;     /* never write the last cell: it scrolls */
    for (; i < w && i < 511 && s[i]; i++) buf[i] = (s[i] < 32 || s[i] > 126) ? (s[i] >= 0xA0 && s[i] < 0x100 ? s[i] : '?') : s[i];
    for (; i < w && i < 511; i++) buf[i] = ' ';
    buf[i] = 0;
    ST->ConOut->SetAttribute(ST->ConOut, attr);
    ST->ConOut->SetCursorPosition(ST->ConOut, x, y);
    ST->ConOut->OutputString(ST->ConOut, buf);
}
static VOID Cls(VOID) { if (Gfx) return; ST->ConOut->SetAttribute(ST->ConOut, A_NORM); ST->ConOut->ClearScreen(ST->ConOut); }

static EFI_INPUT_KEY Key(VOID) {
    if (Gfx) return GuiKey();
    EFI_INPUT_KEY k; UINTN idx;
    for (;;) {
        BS->WaitForEvent(1, &ST->ConIn->WaitForKey, &idx);
        if (!EFI_ERROR(ST->ConIn->ReadKeyStroke(ST->ConIn, &k))) return k;
    }
}
#define SC_UP 1
#define SC_DOWN 2
#define SC_RIGHT 3
#define SC_LEFT 4
#define SC_HOME 5
#define SC_END 6
#define SC_PGUP 9
#define SC_PGDN 10
#define SC_F1 11
#define SC_ESC 0x17

/* centered box with lines; returns top-left */
static VOID Box(CHAR16 *title, CHAR16 **lines, UINTN n, UINTN attr, UINTN minw, UINTN *ox, UINTN *oy) {
    UINTN w = StrLen(title) + 6, i;
    for (i = 0; i < n; i++) if (StrLen(lines[i]) + 4 > w) w = StrLen(lines[i]) + 4;
    if (w < minw) w = minw;
    if (w > W - 2) w = W - 2;
    UINTN h = n + 4, x = (W - w) / 2, y = (H > h ? (H - h) / 2 : 0);
    CHAR16 bar[512]; UINTN j;
    bar[0] = '+'; for (j = 1; j < w - 1; j++) bar[j] = '-'; bar[w - 1] = '+'; bar[w] = 0;
    At(x, y, attr, bar, w); At(x, y + h - 1, attr, bar, w);
    CHAR16 t[128]; SPrint(t, sizeof(t), L" %s ", title); At(x + 2, y, attr, t, StrLen(t));
    for (j = 1; j < h - 1; j++) { At(x, y + j, attr, L"|", 1); At(x + 1, y + j, attr, L"", w - 2); At(x + w - 1, y + j, attr, L"|", 1); }
    for (i = 0; i < n; i++) At(x + 2, y + 2 + i, attr, lines[i], w - 4);
    if (ox) *ox = x; if (oy) *oy = y;
}

/* a progress box for long writes (file-system resize / format) */
static VOID Progress(CHAR8 *what, UINT32 pm) {
    if (Gfx) { GuiProgress(what, pm); return; }
    CHAR16 w[70], bar[64], *l[3]; UINTN i, n = 50, k = pm > 1000 ? n : pm * n / 1000;
    for (i = 0; what[i] && i < 69; i++) w[i] = (UINT8)what[i];
    w[i] = 0;
    for (i = 0; i < n; i++) bar[i] = i < k ? '#' : '.';
    SPrint(bar + n, sizeof(bar) - n * 2, L" %3d%%", pm > 1000 ? 100 : pm / 10);
    l[0] = w; l[1] = bar; l[2] = L"Do not power off.";
    Box(L"Applying", l, 3, A_BOX, 62, NULL, NULL);
}

/* split text on '\n' into lines (in place) */
static UINTN Split(CHAR16 *t, CHAR16 **lines, UINTN max) {
    UINTN n = 0; lines[n++] = t;
    for (; *t && n < max; t++) {          /* SPrint turns \n into \r\n */
        if (*t == '\r') *t = 0;
        else if (*t == '\n') { *t = 0; lines[n++] = t + 1; }
    }
    return n;
}
static VOID Note(CHAR16 *title, CHAR16 *text, UINTN attr) {
    if (Gfx) { GuiNote(title, text, attr == A_WARN); return; }
    CHAR16 *l[32]; CHAR16 buf[2048]; StrCpy(buf, text);
    UINTN n = Split(buf, l, 30); l[n++] = L""; l[n++] = L"Press any key";
    Box(title, l, n, attr, 30, NULL, NULL); Key();
}
static BOOLEAN Ask(CHAR16 *title, CHAR16 *text, UINTN attr) {
    if (Gfx) return GuiAsk(title, text, attr == A_WARN);
    CHAR16 *l[32]; CHAR16 buf[2048]; StrCpy(buf, text);
    UINTN n = Split(buf, l, 30); l[n++] = L""; l[n++] = L"Y = yes    N / Esc = no";
    Box(title, l, n, attr, 30, NULL, NULL);
    for (;;) { EFI_INPUT_KEY k = Key();
        if (k.UnicodeChar == 'y' || k.UnicodeChar == 'Y') return TRUE;
        if (k.UnicodeChar == 'n' || k.UnicodeChar == 'N' || k.ScanCode == SC_ESC) return FALSE; }
}
/* text input; returns FALSE on Esc */
static BOOLEAN InputBox(CHAR16 *title, CHAR16 *text, CHAR16 *buf, UINTN max) {
    if (Gfx) return GuiInput(title, text, buf, max);
    CHAR16 *l[32]; CHAR16 tb[2048]; StrCpy(tb, text);
    UINTN n = Split(tb, l, 28); l[n++] = L""; UINTN fl = n; l[n++] = L""; l[n++] = L""; l[n++] = L"Enter = OK    Esc = cancel";
    UINTN x, y, fw = max + 3; if (fw > W - 8) fw = W - 8;
    Box(title, l, n, A_BOX, fw + 4, &x, &y);
    UINTN len = StrLen(buf);
    for (;;) {
        CHAR16 show[300]; UINTN off = len + 1 > fw ? len + 1 - fw : 0;
        SPrint(show, sizeof(show), L"%s_", buf + off);
        At(x + 2, y + 2 + fl, A_FIELD, show, fw);
        EFI_INPUT_KEY k = Key();
        if (k.ScanCode == SC_ESC) return FALSE;
        if (k.UnicodeChar == CHAR_CARRIAGE_RETURN) return TRUE;
        if (k.UnicodeChar == CHAR_BACKSPACE) { if (len) buf[--len] = 0; continue; }
        if (k.UnicodeChar >= 32 && k.UnicodeChar < 127 && len < max) { buf[len++] = k.UnicodeChar; buf[len] = 0; }
    }
}
/* pick from a list; returns index or -1 */
static int Choose(CHAR16 *title, CHAR16 *text, CHAR16 **items, UINTN n, UINTN def) {
    if (Gfx) return GuiChoose(title, text, items, n, def);
    CHAR16 *l[48]; CHAR16 tb[1024]; StrCpy(tb, text);
    UINTN nt = Split(tb, l, 8), i; l[nt++] = L"";
    UINTN first = nt;
    CHAR16 it[32][80];
    for (i = 0; i < n && i < 32; i++) { SPrint(it[i], sizeof(it[i]), L" %2d  %s ", i + 1, items[i]); l[nt++] = it[i]; }
    l[nt++] = L""; l[nt++] = L"Up/Down + Enter, or the number.  Esc = cancel";
    UINTN x, y, sel = def; Box(title, l, nt, A_BOX, 40, &x, &y);
    UINTN bw = 0; for (i = 0; i < nt; i++) if (StrLen(l[i]) > bw) bw = StrLen(l[i]);
    UINTN num = 0;
    for (;;) {
        for (i = 0; i < n; i++) At(x + 2, y + 2 + first + i, i == sel ? A_SEL : A_BOX, it[i], bw);
        EFI_INPUT_KEY k = Key();
        if (k.ScanCode == SC_ESC) return -1;
        if (k.ScanCode == SC_UP && sel > 0) sel--;
        if (k.ScanCode == SC_DOWN && sel + 1 < n) sel++;
        if (k.UnicodeChar == CHAR_CARRIAGE_RETURN) return (int)sel;
        if (k.UnicodeChar >= '0' && k.UnicodeChar <= '9') {
            num = (num * 10 + (k.UnicodeChar - '0')) % 100;
            if (num >= 1 && num <= n) sel = num - 1; else { num = k.UnicodeChar - '0'; if (num >= 1 && num <= n) sel = num - 1; }
        } else num = 0;
    }
}

/* ---------------------------------------------------------------- file-system detection */
static VOID Ascii(CHAR16 *out, UINT8 *p, UINTN n) {     /* fixed-width, trailing spaces/NULs trimmed */
    UINTN i; for (i = 0; i < n && p[i]; i++) out[i] = (p[i] >= 32 && p[i] < 127) ? p[i] : '?';
    out[i] = 0; while (i && out[i - 1] == ' ') out[--i] = 0;
}
static VOID Detect(DISK *d, UINT64 s, UINT64 e, FSI *f) {
    ZeroMem(f, sizeof(*f));
    UINT64 bytes = (e - s + 1) * d->Bs;
    UINTN n = 68 * 1024; if (bytes < n) n = (UINTN)bytes & ~(UINTN)(d->Bs - 1);
    if (n < 4096) return;
    UINT8 *b = AllocateZeroPool(68 * 1024); if (!b) return;
    if (EFI_ERROR(Rd(d, s * d->Bs, n, b))) { StrCpy(f->Fs, L"(read err)"); FreePool(b); return; }
    UINT8 *x = b + 1024;
    if (!CompareMem(b + 3, "NTFS    ", 8)) {
        StrCpy(f->Fs, L"ntfs"); f->FsBytes = (Le64(b + 0x28) + 1) * Le16(b + 0x0B);
    } else if (!CompareMem(b + 3, "EXFAT   ", 8)) {
        StrCpy(f->Fs, L"exfat"); f->FsBytes = Le64(b + 0x48) << b[0x6C];
    } else if (!CompareMem(b + 3, "-FVE-FS-", 8)) {
        StrCpy(f->Fs, L"bitlocker");
    } else if (b[510] == 0x55 && b[511] == 0xAA && Le16(b + 0x0B) >= 512 && b[0x0D] && b[0x10] &&
               (!CompareMem(b + 0x52, "FAT32", 5) || !CompareMem(b + 0x36, "FAT1", 4))) {
        UINT32 bps = Le16(b + 0x0B), tot = Le16(b + 0x13) ? Le16(b + 0x13) : Le32(b + 0x20);
        f->FsBytes = (UINT64)tot * bps;
        if (!CompareMem(b + 0x52, "FAT32", 5)) {
            StrCpy(f->Fs, L"fat32"); Ascii(f->Label, b + 0x47, 11);
            UINT32 spc = b[0x0D], rs = Le16(b + 0x0E), fsz = Le32(b + 0x24), fsinfo = Le16(b + 0x30);
            UINT64 cl = (tot - rs - (UINT64)b[0x10] * fsz) / spc;
            if (fsinfo && (UINT64)fsinfo * bps + 512 <= n) {
                UINT8 *fi = b + fsinfo * bps;
                if (Le32(fi) == 0x41615252 && Le32(fi + 484) == 0x61417272 && Le32(fi + 488) <= cl)
                    f->Used = (cl - Le32(fi + 488)) * spc * bps;
            }
        } else { StrCpy(f->Fs, b[0x3A] == '2' ? L"fat12" : L"fat16"); Ascii(f->Label, b + 0x2B, 11); }
        if (!StrCmp(f->Label, L"NO NAME")) f->Label[0] = 0;
    } else if (!CompareMem(b + 32, "NXSB", 4)) {
        StrCpy(f->Fs, L"apfs"); f->FsBytes = Le64(b + 0x28) * Le32(b + 0x24);
    } else if (x[0] == 'H' && (x[1] == '+' || x[1] == 'X')) {
        StrCpy(f->Fs, x[1] == '+' ? L"hfs+" : L"hfsx"); f->FsBytes = (UINT64)Be32(x + 0x2C) * Be32(x + 0x28);
        f->Used = (UINT64)(Be32(x + 0x2C) - Be32(x + 0x30)) * Be32(x + 0x28);
    } else if (Le16(x + 56) == 0xEF53) {
        UINT32 inc = Le32(x + 0x60), bsz = 1024U << Le32(x + 0x18);
        UINT64 blk = Le32(x + 4), fr = Le32(x + 0x0C);
        if (inc & 0x80) { blk |= (UINT64)Le32(x + 0x150) << 32; fr |= (UINT64)Le32(x + 0x158) << 32; }
        StrCpy(f->Fs, (inc & 0x40) ? L"ext4" : (Le32(x + 0x5C) & 4) ? L"ext3" : L"ext2");
        Ascii(f->Label, x + 0x78, 16); f->FsBytes = blk * bsz; f->Used = (blk - fr) * bsz;
    } else if (n >= 0x10000 + 0x200 && !CompareMem(b + 0x10040, "_BHRfS_M", 8)) {
        StrCpy(f->Fs, L"btrfs"); Ascii(f->Label, b + 0x1012B, 39);
        f->FsBytes = Le64(b + 0x10070); f->Used = Le64(b + 0x10078);
    } else if (!CompareMem(b + 4096 - 10, "SWAPSPACE2", 10) || !CompareMem(b + 4096 - 10, "SWAP-SPACE", 10)) {
        StrCpy(f->Fs, L"swap"); Ascii(f->Label, b + 1024 + 28, 16); f->FsBytes = ((UINT64)Le32(b + 1028) + 1) * 4096;
    } else if (!CompareMem(b, "LUKS\xba\xbe", 6)) {
        StrCpy(f->Fs, L"luks");
    } else if (!CompareMem(b + 512, "LABELONE", 8)) {
        StrCpy(f->Fs, L"lvm2 pv");
    } else if (!CompareMem(b, "XFSB", 4)) {
        StrCpy(f->Fs, L"xfs"); Ascii(f->Label, b + 108, 12); f->FsBytes = Be64(b + 8) * Be32(b + 4);
    } else {
        UINTN i; for (i = 0; i < 4096 && !b[i]; i++) ;
        StrCpy(f->Fs, i == 4096 ? L"" : L"unknown");
    }
    FreePool(b);
}
static VOID AddVolInfo(FSI *f, EFI_GUID *g) {
    for (UINT32 i = 0; i < NVols; i++) if (GuidEq(&Vols[i].G, g)) {
        if (!f->Used && Vols[i].Size >= Vols[i].Free) f->Used = Vols[i].Size - Vols[i].Free;
        if (!f->Label[0]) StrCpy(f->Label, Vols[i].Label);
    }
}
/* info for a working-table entry: NULL if it is new / will be formatted */
static FSI *Info(DISK *d, UINT32 i) {
    if (d->X[i].Flags & (X_WIPE | X_FAT32)) return NULL;
    for (UINT32 j = 0; j < d->On; j++)
        if (GuidEq(&d->OUniq[j], &E(d, i)->Uniq)) return &d->OInfo[j];     /* by GUID: a moved partition keeps its FS */
    return NULL;
}
static BOOLEAN IsBoot(DISK *d, UINT32 i) { for (UINT32 k = 0; k < NBoot; k++) if (GuidEq(&E(d, i)->Uniq, &BootGuid[k])) return TRUE; return FALSE; }
static VOID AddBoot(EFI_GUID *g) { for (UINT32 k = 0; k < NBoot; k++) if (GuidEq(g, &BootGuid[k])) return; if (NBoot < 8) BootGuid[NBoot++] = *g; }

/* ---------------------------------------------------------------- loading */
static BOOLEAN HdrOk(DISK *d, UINT8 *sec, UINT64 lba, GPTH *h) {
    CopyMem(h, sec, sizeof(GPTH));
    if (h->Sig != GPT_SIG || h->HSize < 92 || h->HSize > d->Bs || h->My != lba) return FALSE;
    UINT32 c = h->HCrc; P32(sec + 16, 0); UINT32 cc = Crc(sec, h->HSize); P32(sec + 16, c);
    if (c != cc) return FALSE;
    if (h->ESz < 128 || h->ESz > 4096 || h->NEnt == 0 || (UINT64)h->NEnt * h->ESz > 4 * MIB) return FALSE;
    if (h->First > h->Last || h->Last >= d->NBlk) return FALSE;
    return TRUE;
}
static UINT8 *LoadEnt(DISK *d, GPTH *h) {
    UINTN sz = (UINTN)h->NEnt * h->ESz; UINTN rsz = (UINTN)Up(sz, d->Bs);
    UINT8 *e = AllocateZeroPool(rsz);
    if (!e) return NULL;
    if (EFI_ERROR(Rd(d, h->EntLba * d->Bs, rsz, e)) || Crc(e, sz) != h->ECrc) { FreePool(e); return NULL; }
    return e;
}
static VOID FreeTable(DISK *d) {
    if (d->Ent) FreePool(d->Ent); if (d->X) FreePool(d->X);
    if (d->OUniq) FreePool(d->OUniq); if (d->OStart) FreePool(d->OStart); if (d->OEnd) FreePool(d->OEnd); if (d->OInfo) FreePool(d->OInfo);
    d->Ent = NULL; d->X = NULL; d->OUniq = NULL; d->OStart = NULL; d->OEnd = NULL; d->OInfo = NULL; d->On = 0;
    for (UINT32 i = 0; i < d->NOps; i++) { if (d->Undo[i].Ent) FreePool(d->Undo[i].Ent); if (d->Undo[i].X) FreePool(d->Undo[i].X); FreePool(d->Op[i]); }
    d->NOps = 0; d->Repair = d->NewTable = FALSE;
}
static VOID LoadDisk(DISK *d) {
    FreeTable(d);
    d->Kind = K_NONE; d->Status[0] = 0;
    UINT8 *sec = AllocateZeroPool(d->Bs * 2); GPTH p, b; BOOLEAN pok, bok; UINT8 *pe = NULL, *be = NULL;
    Rd(d, d->Bs, d->Bs, sec);
    pok = HdrOk(d, sec, 1, &p); if (pok) pe = LoadEnt(d, &p);
    UINT64 alt = pok ? p.Alt : d->NBlk - 1; if (alt >= d->NBlk) alt = d->NBlk - 1;
    Rd(d, alt * d->Bs, d->Bs, sec);
    bok = HdrOk(d, sec, alt, &b); if (bok) be = LoadEnt(d, &b);
    if (!bok && alt != d->NBlk - 1) {      /* disk grew? backup may still be at the very end */
        Rd(d, (d->NBlk - 1) * d->Bs, d->Bs, sec);
        bok = HdrOk(d, sec, d->NBlk - 1, &b); if (bok) be = LoadEnt(d, &b);
    }
    if (pe || be) {
        d->Kind = K_GPT;
        if (pe) { d->Hdr = p; d->Ent = pe; if (be) FreePool(be); }
        else { d->Hdr = b; d->Hdr.My = 1; d->Hdr.Alt = b.My; d->Hdr.EntLba = 2; d->Ent = be; }
        d->NEnt = d->Hdr.NEnt; d->ESz = d->Hdr.ESz;
        if (!pe) { d->Repair = TRUE; StrCpy(d->Status, L"Primary GPT is damaged; the backup copy was loaded. Apply rewrites both."); }
        else if (!be) { d->Repair = TRUE; StrCpy(d->Status, L"Backup GPT is damaged or missing. Apply rewrites it."); }
        else if (d->Hdr.Alt != d->NBlk - 1) SPrint(d->Status, sizeof(d->Status), L"Note: backup GPT is not at the end of the disk (disk was enlarged?).");
    } else {
        Rd(d, 0, d->Bs, sec);
        if (sec[510] == 0x55 && sec[511] == 0xAA) {
            BOOLEAN any = FALSE, prot = FALSE;
            for (int i = 0; i < 4; i++) {
                UINT8 *m = sec + 446 + i * 16; d->MT[i] = m[4];
                d->MS[i] = Le32(m + 8); d->ME[i] = d->MS[i] + Le32(m + 12) - 1;
                if (m[4] == 0xEE) prot = TRUE; else if (m[4] && Le32(m + 12)) any = TRUE; else d->MT[i] = 0;
            }
            if (prot) { d->Kind = K_BADGPT; StrCpy(d->Status, L"GPT disk, but both GPT copies are damaged. Read-only. (G creates a new, empty GPT.)"); }
            else if (any) {
                d->Kind = K_MBR; StrCpy(d->Status, L"MBR (DOS) partition table: shown read-only.");
                for (int i = 0; i < 4; i++) if (d->MT[i] && d->ME[i] < d->NBlk) Detect(d, d->MS[i], d->ME[i], &d->MInfo[i]);
            }
        }
        if (d->Kind == K_NONE) StrCpy(d->Status, L"No partition table. Press G to create a GPT.");
    }
    FreePool(sec);
    if (d->Kind == K_GPT) {
        d->X = AllocateZeroPool(sizeof(ENTX) * d->NEnt);
        UINT32 n = 0, i;
        for (i = 0; i < d->NEnt; i++) if (Used(d, i)) n++;
        d->OUniq = AllocateZeroPool(sizeof(EFI_GUID) * (n + 1)); d->OStart = AllocateZeroPool(8 * (n + 1)); d->OEnd = AllocateZeroPool(8 * (n + 1));
        d->OInfo = AllocateZeroPool(sizeof(FSI) * (n + 1));
        for (i = 0; i < d->NEnt; i++) if (Used(d, i)) {
            GPTE *e = E(d, i);
            d->OUniq[d->On] = e->Uniq; d->OStart[d->On] = e->Start; d->OEnd[d->On] = e->End;
            if (e->End >= e->Start && e->End < d->NBlk) Detect(d, e->Start, e->End, &d->OInfo[d->On]);
            AddVolInfo(&d->OInfo[d->On], &e->Uniq);
            d->On++;
        }
        if (d->Repair) {    /* queue the repair as a visible, undoable operation */
            d->Undo[0].Ent = Dup((UINTN)d->NEnt * d->ESz, d->Ent);
            d->Undo[0].X = Dup(sizeof(ENTX) * d->NEnt, d->X);
            d->Undo[0].Hdr = d->Hdr; d->Undo[0].Kind = d->Kind; d->Undo[0].Repair = FALSE; d->Undo[0].NewTable = FALSE;
            d->Op[0] = Dup(64 * 2, L"Repair GPT (write primary and backup copies)"); d->NOps = 1;
        }
    }
}

static VOID DiskName(DISK *d) {
    EFI_DEVICE_PATH *dp = DevicePathFromHandle(d->H);
    CHAR16 *bus = L"Disk"; BOOLEAN ata = FALSE, scsi = FALSE;
    for (EFI_DEVICE_PATH *n = dp; n && !IsDevicePathEnd(n); n = NextDevicePathNode(n)) {
        if (DevicePathType(n) != MESSAGING_DEVICE_PATH) continue;
        switch (DevicePathSubType(n)) {
        case 0x17: bus = L"NVMe"; d->Bus = DK_NVME; break;
        case 0x12: bus = L"SATA"; ata = TRUE; d->Bus = DK_HDD; break;
        case 0x01: bus = L"ATA"; ata = TRUE; d->Bus = DK_HDD; break;
        case 0x05: bus = L"USB"; scsi = TRUE; d->Bus = DK_USB; break;
        case 0x02: bus = L"SCSI"; scsi = TRUE; d->Bus = DK_HDD; break;
        case 0x1A: bus = L"SD"; d->Bus = DK_SD; break;
        case 0x1D: bus = L"eMMC"; d->Bus = DK_SD; break;
        }
    }
    CHAR16 model[48] = L""; DINFO *di = NULL;
    if (!EFI_ERROR(BS->HandleProtocol(d->H, &gDiskInfoGuid, (VOID **)&di)) && di) {
        UINT8 *buf = AllocateZeroPool(4096); UINT32 sz = 512;
        if (ata && !EFI_ERROR(di->Identify(di, buf, &sz)) && sz >= 94) {      /* ATA IDENTIFY words 27-46 */
            UINT8 sw[40]; for (int i = 0; i < 40; i += 2) { sw[i] = buf[54 + i + 1]; sw[i + 1] = buf[54 + i]; }
            Ascii(model, sw, 40);
        } else if (scsi) { sz = 96; if (!EFI_ERROR(di->Inquiry(di, buf, &sz)) && sz >= 32) { Ascii(model, buf + 8, 24); } }
        FreePool(buf);
        CHAR16 *m = model; while (*m == ' ') m++; if (m != model) StrCpy(model, m);
    }
    CHAR16 sz[32]; Hum(d->NBlk * d->Bs, sz);
    SPrint(d->Name, sizeof(d->Name), L"%s%s%s  %s", bus, model[0] ? L" " : L"", model, sz);
}

static EFI_GUID *HdGuid(EFI_DEVICE_PATH *dp, BOOLEAN mustBeLast) {
    EFI_GUID *g = NULL;
    for (EFI_DEVICE_PATH *n = dp; n && !IsDevicePathEnd(n); n = NextDevicePathNode(n)) {
        g = NULL;
        if (DevicePathType(n) == MEDIA_DEVICE_PATH && DevicePathSubType(n) == MEDIA_HARDDRIVE_DP) {
            HARDDRIVE_DEVICE_PATH *hd = (HARDDRIVE_DEVICE_PATH *)n;
            if (hd->SignatureType == SIGNATURE_TYPE_GUID) { g = (EFI_GUID *)hd->Signature; if (!mustBeLast) return g; }
        }
    }
    return g;
}

static VOID ScanVolumes(VOID) {
    EFI_HANDLE *hs; UINTN n;
    NVols = 0;
    if (EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &FileSystemProtocol, NULL, &n, &hs))) return;
    for (UINTN i = 0; i < n && NVols < 64; i++) {
        EFI_GUID *g = HdGuid(DevicePathFromHandle(hs[i]), TRUE); if (!g) continue;
        EFI_FILE_IO_INTERFACE *fs; EFI_FILE *root;
        if (EFI_ERROR(BS->HandleProtocol(hs[i], &FileSystemProtocol, (VOID **)&fs))) continue;
        if (EFI_ERROR(fs->OpenVolume(fs, &root))) continue;
        EFI_FILE *oc;
        if (!EFI_ERROR(root->Open(root, &oc, L"\\EFI\\OC\\OpenCore.efi", EFI_FILE_MODE_READ, 0))) { oc->Close(oc); AddBoot(g); }
        EFI_FILE_SYSTEM_INFO *fi = LibFileSystemInfo(root);
        if (fi) {
            Vols[NVols].G = *g; Vols[NVols].Size = fi->VolumeSize; Vols[NVols].Free = fi->FreeSpace;
            StrnCpy(Vols[NVols].Label, fi->VolumeLabel, 39); Vols[NVols].Label[39] = 0; NVols++; FreePool(fi);
        }
        root->Close(root);
    }
    FreePool(hs);
}

static VOID ConnectAll(VOID) {     /* like the shell's "connect -r": make sure every disk has a driver */
    EFI_HANDLE *hs; UINTN n;
    if (EFI_ERROR(BS->LocateHandleBuffer(AllHandles, NULL, NULL, &n, &hs))) return;
    for (UINTN i = 0; i < n; i++) BS->ConnectController(hs[i], NULL, NULL, TRUE);
    FreePool(hs);
}

static VOID ScanDisks(VOID) {
    EFI_HANDLE *hs; UINTN n;
    NDisks = 0;
    if (EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &BlockIoProtocol, NULL, &n, &hs))) return;
    for (UINTN i = 0; i < n && NDisks < MAXDISK; i++) {
        EFI_BLOCK_IO *bio; EFI_DISK_IO *dio;
        if (EFI_ERROR(BS->HandleProtocol(hs[i], &BlockIoProtocol, (VOID **)&bio))) continue;
        if (bio->Media->LogicalPartition || !bio->Media->MediaPresent || bio->Media->BlockSize < 512 ||
            bio->Media->BlockSize > 4096 || bio->Media->LastBlock < 2048) continue;
        if (EFI_ERROR(BS->HandleProtocol(hs[i], &DiskIoProtocol, (VOID **)&dio))) continue;
        DISK *d = &Disks[NDisks]; ZeroMem(d, sizeof(*d));
        d->H = hs[i]; d->Bio = bio; d->Dio = dio; d->Mid = bio->Media->MediaId;
        d->Bs = bio->Media->BlockSize; d->NBlk = bio->Media->LastBlock + 1; d->Ro = bio->Media->ReadOnly;
        DiskName(d);
        NDisks++;
        LoadDisk(d);
        if (NBoot && d->Kind == K_GPT) for (UINT32 j = 0; j < d->NEnt; j++) if (Used(d, j) && IsBoot(d, j)) d->BootDisk = TRUE;
    }
    FreePool(hs);
}

/* ---------------------------------------------------------------- rows + drawing */
static VOID BuildRows(DISK *d) {
    NRows = 0;
    if (d->Kind == K_GPT) {
        UINT32 idx[256], n = 0, i, j;
        for (i = 0; i < d->NEnt && n < 256; i++) if (Used(d, i)) idx[n++] = i;
        for (i = 1; i < n; i++) for (j = i; j > 0 && E(d, idx[j])->Start < E(d, idx[j - 1])->Start; j--) { UINT32 t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t; }
        UINT64 cur = d->Hdr.First, al = AlignB(d);
        for (i = 0; i < n && NRows < MAXROWS - 2; i++) {
            GPTE *e = E(d, idx[i]);
            if (e->Start > cur && e->Start - cur >= al) Rows[NRows++] = (ROW){ 1, 0, cur, e->Start - 1 };
            Rows[NRows++] = (ROW){ 0, idx[i], e->Start, e->End };
            if (e->End + 1 > cur) cur = e->End + 1;
        }
        if (d->Hdr.Last >= cur && d->Hdr.Last - cur + 1 >= al) Rows[NRows++] = (ROW){ 1, 0, cur, d->Hdr.Last };
    } else if (d->Kind == K_MBR) {
        for (UINT32 i = 0; i < 4; i++) if (d->MT[i]) Rows[NRows++] = (ROW){ 0, i, d->MS[i], d->ME[i] };
    } else {
        Rows[NRows++] = (ROW){ 1, 0, 0, d->NBlk - 1 };
    }
    if (Sel >= NRows) Sel = NRows ? NRows - 1 : 0;
}

static UINTN FsColor(CHAR16 *fs) {
    if (!fs || !fs[0]) return EFI_LIGHTGRAY;
    if (fs[0] == 'f' || (fs[0] == 'e' && fs[1] == 'x' && fs[2] == 'f')) return EFI_GREEN;    /* fat*, exfat */
    if (fs[0] == 'n') return EFI_CYAN;
    if (fs[0] == 'e' || fs[0] == 'x') return EFI_BLUE;
    if (fs[0] == 'a' || fs[0] == 'h') return EFI_MAGENTA;
    if (fs[0] == 's') return EFI_RED;
    return EFI_BROWN;
}
static CHAR16 *RowFs(DISK *d, ROW *r) {
    if (r->Free) return L"";
    if (d->Kind == K_MBR) return d->MInfo[r->Slot].Fs;
    if (d->X[r->Slot].Flags & X_FAT32) return L"fat32*";
    FSI *f = Info(d, r->Slot); return f ? f->Fs : L"";
}

static VOID DrawBar(DISK *d, UINTN y) {
    UINTN bw = W - 4, i, x;
    CHAR16 line[512]; for (i = 0; i < bw; i++) line[i] = '.'; line[bw] = 0;
    At(0, y, A_NORM, L" [", 2); At(2, y, ATTR(EFI_DARKGRAY, EFI_BLACK), line, bw); At(2 + bw, y, A_NORM, L"]", 2);
    UINTN selx0 = 0, selx1 = 0;
    for (UINT32 r = 0; r < NRows; r++) {
        UINTN x0 = (UINTN)(Rows[r].S * bw / d->NBlk), x1 = (UINTN)((Rows[r].E + 1) * bw / d->NBlk);
        if (x1 <= x0) x1 = x0 + 1; if (x1 > bw) x1 = bw; if (x0 >= bw) x0 = bw - 1;
        UINTN attr; CHAR16 lab[512];
        if (Rows[r].Free) { attr = ATTR(EFI_DARKGRAY, EFI_BLACK); for (x = 0; x < x1 - x0 && x < 511; x++) lab[x] = '.'; lab[x] = 0; }
        else {
            CHAR16 *fs = RowFs(d, &Rows[r]); CHAR16 sz[32]; Hum((Rows[r].E - Rows[r].S + 1) * d->Bs, sz);
            attr = ATTR(EFI_WHITE, FsColor(fs) == EFI_LIGHTGRAY ? EFI_BLACK : FsColor(fs));
            if (FsColor(fs) == EFI_LIGHTGRAY) attr = ATTR(EFI_BLACK, EFI_LIGHTGRAY);
            SPrint(lab, sizeof(lab), x1 - x0 > StrLen(fs) + StrLen(sz) + 3 ? L"%s %s" : L"%s", fs[0] ? fs : L"?", sz);
            if (StrLen(lab) > x1 - x0) lab[x1 - x0 > 1 ? x1 - x0 - 1 : 0] = 0;
            CHAR16 pad[300]; UINTN w = x1 - x0, l = StrLen(lab), k;
            for (k = 0; k < w; k++) pad[k] = ' '; pad[w] = 0;
            UINTN off = w > l ? (w - l) / 2 : 0; for (k = 0; k < l; k++) pad[off + k] = lab[k];
            if (w > 2) { pad[0] = '|'; }
            StrCpy(lab, pad);
        }
        At(2 + x0, y, attr, lab, x1 - x0);
        if (r == Sel) { selx0 = x0; selx1 = x1; }
    }
    for (i = 0; i < bw; i++) line[i] = (i >= selx0 && i < selx1) ? '^' : ' ';
    At(2, y + 1, ATTR(EFI_YELLOW, EFI_BLACK), line, bw);
}

static BOOLEAN Has(CHAR16 *s, CHAR16 *w) { UINTN n = StrLen(w); for (; *s; s++) if (!StrnCmp(s, w, n)) return TRUE; return FALSE; }
static UINT8 RowCat(VROW *o) {
    if (o->Free) return CAT_FREE;
    if (Has(o->TypeTag, L"esp") || Has(o->TypeTag, L"bios_grub") || Has(o->TypeTag, L"apple-boot") || Has(o->TypeTag, L"xbootldr") || Has(o->TypeTag, L"msrecovery")) return CAT_BOOT;
    if (Has(o->Fs, L"swap") || Has(o->TypeTag, L"swap")) return CAT_SWAP;
    if (Has(o->Fs, L"luks") || Has(o->Fs, L"bitlocker") || Has(o->TypeTag, L"luks")) return CAT_LOCK;
    if (!o->Fs[0]) return CAT_UNKNOWN;
    return CAT_DATA;
}

/* what the main screen shows: built once, drawn by the text UI or the graphical one */
static BOOLEAN MoveLimits(DISK *d, UINT32 slot, UINT64 *lo, UINT64 *hi);
static VOID BuildView(VIEW *v) {
    DISK *d = &Disks[Cur]; CHAR16 sz[32], us[32];
    BuildRows(d);
    SetMem(v, sizeof(*v), 0);
    v->NDisk = NDisks; v->Cur = Cur;
    for (UINT32 i = 0; i < NDisks && i < VMAXDISK; i++) v->DiskKind[i] = Disks[i].Bus;
    for (UINT32 i = 0; i < NDisks && i < VMAXDISK; i++) SPrint(v->DiskTab[i], sizeof(v->DiskTab[i]), L"%s%s", Disks[i].Name, Disks[i].NOps ? L"  *" : L"");
    SPrint(v->DiskLine, sizeof(v->DiskLine), L"%s   %s   %d-byte sectors%s%s", d->Name,
           d->Kind == K_GPT ? L"GPT" : d->Kind == K_MBR ? L"MBR" : d->Kind == K_BADGPT ? L"GPT (damaged)" : L"no partition table",
           d->Bs, d->Ro ? L"   READ-ONLY" : L"", d->BootDisk ? L"   [OpenCore boot disk]" : L"");
    v->BootDisk = d->BootDisk; v->DiskSectors = d->NBlk; v->SectorBytes = d->Bs;
    v->LastUsable = d->Kind == K_GPT ? d->Hdr.Last : d->NBlk - 1;
    v->NRows = NRows < VMAXROWS ? NRows : VMAXROWS; v->Sel = Sel;
    for (UINT32 r = 0; r < v->NRows; r++) {
        ROW *rw = &Rows[r]; VROW *o = &v->Row[r];
        UINT64 bytes = (rw->E - rw->S + 1) * d->Bs;
        o->S = rw->S; o->E = rw->E; o->Free = rw->Free; o->UsedPm = 0xFFFFFFFF;
        Hum(bytes, sz); StrCpy(o->Size, sz); us[0] = 0;
        if (rw->Free) {
            StrCpy(o->Name, L"unallocated");
            if (d->Kind == K_NONE) StrCpy(o->Flags, L"(no partition table)");
            StrCpy(o->TypeTag, o->Flags);
        } else if (d->Kind == K_MBR) {
            FSI *f = &d->MInfo[rw->Slot]; SPrint(o->Num, sizeof(o->Num), L"%3d", rw->Slot + 1);
            StrCpy(o->Fs, f->Fs); StrnCpy(o->Label, f->Label, 40);
            if (f->Used) { Hum(f->Used, us); o->UsedPm = (UINT32)(f->Used / (bytes / 1000 + 1)); }
            SPrint(o->Flags, sizeof(o->Flags), L"MBR type 0x%02x", d->MT[rw->Slot]); StrCpy(o->TypeTag, o->Flags);
        } else {
            GPTE *e = E(d, rw->Slot); FSI *f = Info(d, rw->Slot); int ti = TypeIdx(&e->Type); CHAR16 fl[64] = L"";
            SPrint(o->Num, sizeof(o->Num), L"%3d", rw->Slot + 1);
            StrnCpy(o->Name, e->Name, 36); o->Name[36] = 0;
            StrCpy(o->Fs, RowFs(d, rw));
            if (d->X[rw->Slot].Flags & X_FAT32) { CHAR16 l[16]; Ascii(l, (UINT8 *)d->X[rw->Slot].Label, 11); StrCpy(o->Label, l); }
            else if (f) { StrnCpy(o->Label, f->Label, 40); o->Label[40] = 0; if (f->Used) { Hum(f->Used, us); o->UsedPm = (UINT32)(f->Used / (bytes / 1000 + 1)); } }
            if (d->X[rw->Slot].Flags & X_WIPE) StrCpy(us, L"(new)");
            o->Pending = d->X[rw->Slot].Flags != 0;
            if (IsBoot(d, rw->Slot)) { StrCat(fl, L" [OC]"); o->Boot = TRUE; }
            if (e->Attr & 1) StrCat(fl, L" required");
            if (e->Attr & 2) StrCat(fl, L" no-blockio");
            for (UINT32 j = 0; j < NRows; j++)
                if (j != r && !Rows[j].Free && Rows[j].S <= rw->E && Rows[j].E >= rw->S) { StrCat(fl, L" OVERLAP!"); o->Warn = TRUE; break; }
            if (e->End >= d->NBlk || e->Start < d->Hdr.First || e->End > d->Hdr.Last) { StrCat(fl, L" OUTSIDE!"); o->Warn = TRUE; }
            SPrint(o->Flags, sizeof(o->Flags), L"%s%s", ti >= 0 ? Types[ti].Name : L"unknown type", fl);
            SPrint(o->TypeTag, sizeof(o->TypeTag), L"%s%s", ti >= 0 ? Types[ti].Tag : L"?", fl);
        }
        StrCpy(o->Used, us);
        o->Cat = RowCat(o);
    }
    v->NPending = d->NOps;
    for (UINT32 i = 0; i < 4 && i < d->NOps; i++) StrnCpy(v->Pending[i], d->Op[d->NOps - 1 - i], 159);
    StrnCpy(v->Status, d->Status, 159); StrnCpy(v->Msg, Msg, 159);
    v->CanEdit = d->Kind == K_GPT && !d->Ro;
    v->OnPart = v->NRows && !Rows[Sel].Free; v->OnFree = v->NRows && Rows[Sel].Free;
    v->CanUndo = d->NOps > 0;
    v->CanResize = v->CanEdit && v->OnPart && !Rows[Sel].Free && !IsBoot(d, Rows[Sel].Slot);
    if (v->CanResize && d->Kind == K_GPT) v->CanMove = MoveLimits(d, Rows[Sel].Slot, &v->MoveLo, &v->MoveHi);
}

static VOID Draw(VOID) {
    VIEW *v = Vw;
    BuildView(v);
    if (Gfx) { GuiDraw(v); return; }
    DISK *d = &Disks[Cur]; CHAR16 t[512];
    SPrint(t, sizeof(t), L" OpenCore Partition Manager %s", VERSION);
    At(0, 0, A_TITLE, t, W);
    UINT32 pend = 0; for (UINT32 i = 0; i < NDisks; i++) if (Disks[i].NOps) pend++;
    SPrint(t, sizeof(t), L"Disk %d/%d %s", Cur + 1, NDisks, NDisks > 1 ? L"(Tab: next)" : L"");
    At(W - StrLen(t) - 1, 0, A_TITLE, t, StrLen(t));
    SPrint(t, sizeof(t), L" %s", v->DiskLine);
    At(0, 1, ATTR(EFI_WHITE, EFI_BLACK), t, W);
    At(0, 2, A_NORM, L"", W);
    DrawBar(d, 3);
    At(0, 5, A_NORM, L"", W);
    UINTN cn = 4, cfs = 18, clb = 27, csz = 40, cus = 51, cfl = 62;
    UINTN nw = cfs - cn - 1, fw = W - cfl - 1;
    At(0, 6, A_HEAD, L"  #", cn); At(cn, 6, A_HEAD, L"Name", nw + 1); At(cfs, 6, A_HEAD, L"FS", clb - cfs);
    At(clb, 6, A_HEAD, L"Label", csz - clb); At(csz, 6, A_HEAD, L"Size", cus - csz); At(cus, 6, A_HEAD, L"Used", cfl - cus);
    At(cfl, 6, A_HEAD, L"Flags / type", W - cfl);
    UINTN listy = 7, listh = H - listy - 4;
    if (Sel < Top) Top = Sel;
    if (Sel >= Top + listh) Top = Sel - listh + 1;
    for (UINTN k = 0; k < listh; k++) {
        UINT32 r = (UINT32)(Top + k); UINTN y = listy + k;
        if (r >= v->NRows) { At(0, y, A_NORM, L"", W); continue; }
        VROW *o = &v->Row[r]; UINTN a = r == Sel ? A_SEL : A_NORM;
        At(0, y, a, o->Num, cn); At(cn, y, a, o->Name, nw + 1); At(cfs, y, a, o->Fs, clb - cfs); At(clb, y, a, o->Label, csz - clb);
        At(csz, y, a, o->Size, cus - csz); At(cus, y, a, o->Used, cfl - cus); At(cfl, y, a, fw >= 26 ? o->Flags : o->TypeTag, W - cfl);
    }
    if (d->NOps) {
        SPrint(t, sizeof(t), L" %d pending operation%s: A = apply, U = undo.  Last: %s", d->NOps, d->NOps == 1 ? L"" : L"s", d->Op[d->NOps - 1]);
        At(0, H - 4, ATTR(EFI_YELLOW, EFI_BLUE), t, W);
    } else At(0, H - 4, A_NORM, pend ? L" Pending operations on another disk (Tab)." : L" No pending operations.", W);
    At(0, H - 3, ATTR(EFI_LIGHTRED, EFI_BLACK), d->Status, W);
    At(0, H - 2, ATTR(EFI_LIGHTGREEN, EFI_BLACK), Msg, W);
    At(0, H - 1, A_KEYS, W >= 100 ? L" N new  D delete  R resize  M move  T type  L name  F format FAT32  I info  G new GPT  A apply  U undo  H help  Q quit"
                       : L" N:new D:delete R:resize M:move T:type L:name F:format G:gpt A:apply U:undo H:help Q:quit", W);
}


/* ---------------------------------------------------------------- the file-system code's view of a partition */
typedef struct { DISK *d; UINT64 base; } FSCTX;
static int FsRd(void *c, u64 off, u32 len, void *buf) { FSCTX *x = c; return EFI_ERROR(Rd(x->d, x->base + off, len, buf)) ? -1 : 0; }
static int FsWr(void *c, u64 off, u32 len, const void *buf) { FSCTX *x = c; return EFI_ERROR(Wr(x->d, x->base + off, len, (VOID *)buf)) ? -1 : 0; }
static UINT32 ProgLast = 0xFFFFFFFF; static CHAR8 ProgWhat[64];
static VOID FsProgress(void *c, const char *what, u32 pm) {
    (void)c;
    BOOLEAN same = TRUE; UINTN i;
    for (i = 0; what[i] && i < 63; i++) if (ProgWhat[i] != what[i]) same = FALSE;
    if (ProgWhat[i]) same = FALSE;
    if (same && ProgLast != 0xFFFFFFFF && pm < ProgLast + 10 && pm != 1000) return;
    for (i = 0; what[i] && i < 63; i++) ProgWhat[i] = what[i];
    ProgWhat[i] = 0; ProgLast = pm;
    Progress(ProgWhat, pm);
}
static VOID FsDev(FSDEV *f, FSCTX *x, DISK *d, UINT64 startlba, UINT64 nblocks) {
    ZeroMem(f, sizeof(*f)); x->d = d; x->base = startlba * d->Bs;
    f->ctx = x; f->rd = FsRd; f->wr = FsWr; f->progress = FsProgress; f->size = nblocks * d->Bs; f->sector = d->Bs;
    ProgLast = 0xFFFFFFFF; ProgWhat[0] = 0;
}
static VOID A2U(CHAR16 *o, const char *s, UINTN max) { UINTN i = 0; for (; s[i] && i < max - 1; i++) o[i] = (UINT8)s[i]; o[i] = 0; }
static int FsKind(FSI *f) {      /* 1 = FAT32, 2 = ext2/3/4, 3 = NTFS (grow): the ones that can be resized here */
    if (!f) return 0;
    if (!StrCmp(f->Fs, L"ntfs")) return 3;
    if (!StrCmp(f->Fs, L"fat32")) return 1;
    if (!StrCmp(f->Fs, L"ext2") || !StrCmp(f->Fs, L"ext3") || !StrCmp(f->Fs, L"ext4")) return 2;
    return 0;
}
static int FsProbe(int k, FSDEV *fd, FSRESIZE_INFO *fi) { return k == 1 ? fat32_probe(fd, fi) : k == 2 ? ext4_probe(fd, fi) : ntfs_probe(fd, fi); }
static int FsResize(int k, FSDEV *fd, u64 n) { return k == 1 ? fat32_resize(fd, n) : k == 2 ? ext4_resize(fd, n) : ntfs_resize(fd, n); }
static BOOLEAN Orig(DISK *d, UINT32 i, UINT64 *s, UINT64 *e) {
    if (d->X[i].Flags & X_WIPE) return FALSE;
    for (UINT32 j = 0; j < d->On; j++) if (GuidEq(&d->OUniq[j], &E(d, i)->Uniq)) { *s = d->OStart[j]; *e = d->OEnd[j]; return TRUE; }
    return FALSE;
}

/* ---------------------------------------------------------------- operations */
static VOID Push(DISK *d, CHAR16 *desc) {     /* snapshot BEFORE the change, then log it */
    if (d->NOps >= MAXOPS) return;
    SNAP *s = &d->Undo[d->NOps];
    s->Ent = d->Ent ? Dup((UINTN)d->NEnt * d->ESz, d->Ent) : NULL;
    s->X = d->X ? Dup(sizeof(ENTX) * d->NEnt, d->X) : NULL;
    s->Hdr = d->Hdr; s->Kind = d->Kind; s->Repair = d->Repair; s->NewTable = d->NewTable;
    d->Op[d->NOps] = Dup((StrLen(desc) + 1) * 2, desc);
    d->NOps++;
    SPrint(Msg, sizeof(Msg), L" Queued: %s", desc);
}
static VOID Undo(DISK *d) {
    if (!d->NOps) { StrCpy(Msg, L" Nothing to undo."); return; }
    SNAP *s = &d->Undo[--d->NOps];
    if (d->Kind == K_GPT && s->Kind == K_GPT && s->Hdr.NEnt == d->NEnt) {
        CopyMem(d->Ent, s->Ent, (UINTN)d->NEnt * d->ESz); CopyMem(d->X, s->X, sizeof(ENTX) * d->NEnt);
        if (s->Ent) FreePool(s->Ent); if (s->X) FreePool(s->X);
    } else {   /* undoing "new GPT": go back to the table that was there */
        if (d->Ent) FreePool(d->Ent); if (d->X) FreePool(d->X);
        d->Ent = s->Ent; d->X = s->X; d->NEnt = s->Hdr.NEnt; d->ESz = s->Hdr.ESz;
    }
    d->Hdr = s->Hdr; d->Kind = s->Kind; d->Repair = s->Repair; d->NewTable = s->NewTable;
    if (d->Kind == K_NONE) StrCpy(d->Status, L"No partition table. Press G to create a GPT.");
    else if (d->Kind == K_MBR) StrCpy(d->Status, L"MBR (DOS) partition table: shown read-only.");
    else if (d->Kind == K_BADGPT) StrCpy(d->Status, L"GPT disk, but both GPT copies are damaged. Read-only. (G creates a new, empty GPT.)");
    else if (!d->NewTable && !d->Repair && d->Status[0] == 'N' && d->Status[1] == 'e') d->Status[0] = 0;
    SPrint(Msg, sizeof(Msg), L" Undone: %s", d->Op[d->NOps]); FreePool(d->Op[d->NOps]);
}

static BOOLEAN Editable(DISK *d, BOOLEAN needPart) {
    if (d->Ro) { Note(L"Read-only", L"This disk is read-only.", A_WARN); return FALSE; }
    if (d->Kind != K_GPT) { Note(L"Not a GPT disk", d->Kind == K_MBR ? L"MBR disks are shown read-only.\nPress G to replace the table with a new GPT (erases it)." : L"There is no usable partition table.\nPress G to create a new GPT.", A_WARN); return FALSE; }
    if (needPart && (!NRows || Rows[Sel].Free)) { StrCpy(Msg, L" Select a partition first."); return FALSE; }
    return TRUE;
}
static BOOLEAN NotBoot(DISK *d, UINT32 slot) {
    if (!IsBoot(d, slot)) return TRUE;
    Note(L"Protected", L"OpenCore is on this partition, so it can't be changed here.", A_WARN);
    return FALSE;
}
static VOID SetName(GPTE *e, CHAR16 *s) { ZeroMem(e->Name, sizeof(e->Name)); StrnCpy(e->Name, s, 35); }

static int PickType(CHAR16 *title, int def) {
    CHAR16 *items[NTYPES]; for (UINTN i = 0; i < NTYPES; i++) items[i] = Types[i].Name;
    return Choose(title, L"Partition type:", items, NTYPES, def < 0 ? T_MSDATA : (UINTN)def);
}
static BOOLEAN AskLabel(CHAR8 *out) {
    CHAR16 l[16] = L"";
    if (!InputBox(L"FAT32 label", L"Volume label (up to 11 characters, may be empty):", l, 11)) return FALSE;
    SetMem(out, 11, ' '); out[11] = 0;
    for (UINTN i = 0; i < 11 && l[i]; i++) { CHAR16 c = l[i]; if (c >= 'a' && c <= 'z') c -= 32;
        for (CHAR16 *b = L"\"*+,./:;<=>?[\\]|"; *b; b++) if (*b == c) c = '_';
        out[i] = (CHAR8)c; }
    return TRUE;
}
#define FAT32_MIN (34 * MIB)

static VOID OpNew(DISK *d) {
    if (!Editable(d, FALSE)) return;
    if (!NRows || !Rows[Sel].Free) { StrCpy(Msg, L" Select unallocated space first."); return; }
    UINT32 slot; for (slot = 0; slot < d->NEnt && Used(d, slot); slot++) ;
    if (slot == d->NEnt) { Note(L"Table full", L"All partition entries are in use.", A_WARN); return; }
    UINT64 al = AlignB(d), s = Up(Rows[Sel].S, al), gend = Rows[Sel].E;
    if (s > gend) { StrCpy(Msg, L" Not enough space here."); return; }
    UINT64 maxb = (gend - s + 1) * d->Bs; CHAR16 mx[32], txt[256], buf[32] = L"max";
    Hum(maxb, mx);
    SPrint(txt, sizeof(txt), L"Size of the new partition (up to %s).\nExamples: 512M, 20G, 1.5T, 50%%, max", mx);
    if (!InputBox(L"New partition", txt, buf, 20)) return;
    UINT64 bytes = ParseSize(buf, maxb);
    if (!bytes || bytes > maxb) { Note(L"Size", L"That size doesn't fit (or couldn't be read).", A_WARN); return; }
    UINT64 nb = bytes / d->Bs, e;
    if (bytes == maxb) { e = (gend + 1) / al * al - 1; if (e < s + al - 1) e = gend; }
    else { e = s + Up(nb, al) - 1; if (e > gend) e = gend; }
    if (e < s + al - 1 && e != gend) { Note(L"Size", L"Partitions must be at least 1 MiB.", A_WARN); return; }
    int t = PickType(L"New partition", T_MSDATA); if (t < 0) return;
    CHAR16 name[40] = L"";
    if (!InputBox(L"New partition", L"Partition name (GPT label, optional):", name, 35)) return;
    BOOLEAN fat = FALSE; CHAR8 lab[12];
    if ((t == T_ESP || t == T_MSDATA) && (e - s + 1) * d->Bs >= FAT32_MIN) {
        if (Ask(L"New partition", L"Format it as FAT32 when the changes are applied?", A_BOX)) { if (!AskLabel(lab)) return; fat = TRUE; }
    }
    CHAR16 desc[160]; Hum((e - s + 1) * d->Bs, mx);
    SPrint(desc, sizeof(desc), L"Create #%d  %s  %s%s", slot + 1, mx, Types[t].Name, fat ? L", format FAT32" : L"");
    Push(d, desc);
    GPTE *pe = E(d, slot); ZeroMem(pe, d->ESz);
    pe->Type = Types[t].G; NewGuid(&pe->Uniq); pe->Start = s; pe->End = e; SetName(pe, name);
    d->X[slot].Flags = X_WIPE | (fat ? X_FAT32 : 0);
    if (fat) CopyMem(d->X[slot].Label, lab, 12);
    BuildRows(d); for (UINT32 r = 0; r < NRows; r++) if (!Rows[r].Free && Rows[r].Slot == slot) Sel = r;
}

static VOID OpDelete(DISK *d) {
    if (!Editable(d, TRUE)) return;
    UINT32 slot = Rows[Sel].Slot; if (!NotBoot(d, slot)) return;
    FSI *f = Info(d, slot); CHAR16 txt[300], sz[32], nm[40];
    Hum((Rows[Sel].E - Rows[Sel].S + 1) * d->Bs, sz); StrnCpy(nm, E(d, slot)->Name, 36); nm[36] = 0;
    SPrint(txt, sizeof(txt), L"Delete partition #%d (%s%s%s, %s)?\nEverything on it will be lost once you apply.", slot + 1,
           f && f->Fs[0] ? f->Fs : L"no file system", nm[0] ? L", " : L"", nm, sz);
    if (f && f->Fs[0] && !Ask(L"Delete", txt, A_WARN)) return;
    CHAR16 desc[160]; SPrint(desc, sizeof(desc), L"Delete #%d  %s  %s", slot + 1, sz, f && f->Fs[0] ? f->Fs : L"");
    Push(d, desc);
    ZeroMem(E(d, slot), d->ESz); d->X[slot].Flags = 0;
}

/* what a resize of the selected partition may do */
typedef struct { UINT32 slot; UINT64 lim, minb, maxb, curb; BOOLEAN hasfs, known, withfs; CHAR16 why[200]; } RSZ;
static BOOLEAN ResizePrep(DISK *d, RSZ *z) {
    if (!Editable(d, TRUE)) return FALSE;
    SetMem(z, sizeof(*z), 0);
    UINT32 slot = z->slot = Rows[Sel].Slot; if (!NotBoot(d, slot)) return FALSE;
    GPTE *e = E(d, slot); FSI *f = Info(d, slot);
    UINT64 lim = d->Hdr.Last, al = AlignB(d);
    for (UINT32 i = 0; i < d->NEnt; i++) if (i != slot && Used(d, i) && E(d, i)->Start > e->Start && E(d, i)->Start - 1 < lim) lim = E(d, i)->Start - 1;
    z->lim = lim;
    z->curb = (e->End - e->Start + 1) * d->Bs; z->maxb = (lim - e->Start + 1) * d->Bs; z->minb = al * d->Bs;
    z->hasfs = f && f->Fs[0]; z->known = f && f->FsBytes;
    UINT64 os, oe;
    if (d->X[slot].Flags & X_FAT32) { z->hasfs = FALSE; z->minb = FAT32_MIN; }
    if (z->hasfs && FsKind(f) && Orig(d, slot, &os, &oe)) {
        /* this one can be resized with its file system: ask the file-system code what it allows */
        FSDEV fd; FSCTX fx; FSRESIZE_INFO fi;
        FsDev(&fd, &fx, d, os, oe - os + 1); fd.progress = NULL;
        int r = FsProbe(FsKind(f), &fd, &fi);
        if (!r && fi.ok) {
            z->withfs = TRUE;
            z->minb = Up(fi.min_bytes, al * d->Bs);
            if (fi.max_bytes && z->maxb > fi.max_bytes) z->maxb = fi.max_bytes / (al * d->Bs) * (al * d->Bs);
        } else { CHAR16 w[170]; A2U(w, fi.why[0] ? fi.why : fd.err, 170); SPrint(z->why, sizeof(z->why), L"Its %s file system can't be resized here: %s.", f->Fs, w); }
    }
    if (!z->withfs && z->hasfs) z->minb = z->known ? f->FsBytes : z->curb;
    if (z->minb > z->curb) z->minb = z->curb;
    if (z->maxb < z->curb) z->maxb = z->curb;
    return TRUE;
}
/* queue the resize to a new last sector (already clamped and aligned) */
static VOID ResizeTo(DISK *d, RSZ *z, UINT64 ne) {
    GPTE *e = E(d, z->slot); FSI *f = Info(d, z->slot);
    CHAR16 c[32], mx[32], txt[400];
    if (ne == e->End) { StrCpy(Msg, L" Size unchanged."); return; }
    if (z->hasfs && !z->withfs && ne > e->End) {
        SPrint(txt, sizeof(txt), L"The partition grows; the %s file system inside it does not.\nGrow it afterwards from its own OS, e.g.\n"
               L"  apfs: diskutil apfs resizeContainer diskXsY 0\n  ntfs: Disk Management > Extend\nContinue?", f->Fs);
        if (!Ask(L"Resize", txt, A_BOX)) return;
    }
    if (z->withfs && ne < e->End) {
        SPrint(txt, sizeof(txt), L"Shrinking moves data out of the part that goes. If the power fails while that is\n"
               L"being written, the %s file system can be damaged. Make sure you have a backup.\nContinue?", f->Fs);
        if (!Ask(L"Resize", txt, A_WARN)) return;
    }
    UINT64 os, oe;
    if (z->withfs && ne < e->End && FsKind(f) == 3 && Orig(d, z->slot, &os, &oe)) {
        /* NTFS: plan the moves now (nothing is written), so a size that can't work is caught before Apply */
        FSDEV fd; FSCTX fx; u64 at = 0;
        FsDev(&fd, &fx, d, os, oe - os + 1);
        int r = ntfs_plan(&fd, (ne - e->Start + 1) * d->Bs, &at);
        if (r < 0) { CHAR16 w[200]; A2U(w, fd.err, 200); SPrint(txt, sizeof(txt), L"It can't be shrunk to that size:\n%s", w); Note(L"Resize", txt, A_WARN); return; }
        if (r > 0) {
            UINT64 al = AlignB(d), n2 = e->Start + Up(divup(at, d->Bs), al) - 1;
            if (n2 > z->lim) n2 = z->lim;
            Hum((n2 - e->Start + 1) * d->Bs, mx);
            SPrint(txt, sizeof(txt), L"The free space is too broken up to move every file below that size (a file's list\n"
                   L"of pieces would no longer fit its record). It does work at %s.\nShrink to %s instead?", mx, mx);
            if (!Ask(L"Resize", txt, A_BOX)) return;
            ne = n2;
        }
    }
    CHAR16 desc[160]; Hum(z->curb, c); Hum((ne - e->Start + 1) * d->Bs, mx);
    SPrint(desc, sizeof(desc), L"Resize #%d  %s -> %s%s%s", z->slot + 1, c, mx, z->withfs ? L" with its " : L"", z->withfs ? f->Fs : L"");
    Push(d, desc);
    e->End = ne;
    if (z->withfs) d->X[z->slot].Flags |= X_FSRESIZE;
    if (z->withfs && FsKind(f) == 3) StrCpy(Msg, L" Windows will check the NTFS volume once, the next time it starts.");
}
/* the end of a partition dragged in the layout bar to sector 'want' */
static VOID OpResizeTo(DISK *d, UINT64 want) {
    RSZ z; if (!ResizePrep(d, &z)) return;
    GPTE *e = E(d, z.slot); UINT64 al = AlignB(d);
    UINT64 last = e->Start + z.maxb / d->Bs - 1; if (last > z.lim) last = z.lim;
    UINT64 first = e->Start + Up(z.minb / d->Bs, al) - 1;
    UINT64 ne;
    if (want >= last) { ne = (last + 1) / al * al - 1; if (ne < first) ne = last; }
    else { ne = e->Start + Up(want + 1 - e->Start, al) - 1; if (ne > last) ne = last; }
    if (ne < first) { ne = first; StrCpy(Msg, L" That is as small as it can be."); }
    if (ne > last) ne = last;
    ResizeTo(d, &z, ne);
}
static VOID OpResize(DISK *d) {
    RSZ z; if (!ResizePrep(d, &z)) return;
    GPTE *e = E(d, z.slot); FSI *f = Info(d, z.slot); UINT64 al = AlignB(d);
    CHAR16 c[32], mn[32], mx[32], txt[800], buf[32] = L"";
    Hum(z.curb, c); Hum(z.minb, mn); Hum(z.maxb, mx);
    SPrint(txt, sizeof(txt), L"Partition #%d is %s. New size: from %s to %s.\n%s%s%s\nThe start stays where it is. Examples: 100G, 250.5G, max",
           z.slot + 1, c, mn, mx,
           z.withfs ? L"Its " : L"", z.withfs ? f->Fs : L"",
           z.withfs ? L" file system is resized with it (data is moved as needed)." :
           z.why[0] ? z.why : !z.hasfs ? L"" : z.known ? L"Minimum = size of its file system (shrink the file system from its own OS first)."
                                                     : L"Its file system size is unknown, so it can only grow.");
    if (!InputBox(L"Resize", txt, buf, 20)) return;
    UINT64 bytes = ParseSize(buf, z.maxb);
    if (!bytes) { Note(L"Resize", L"Couldn't read that size.", A_WARN); return; }
    if (bytes > z.maxb + al * d->Bs) { SPrint(txt, sizeof(txt), L"It can't be bigger than %s.", mx); Note(L"Resize", txt, A_WARN); return; }
    UINT64 ne, last = e->Start + z.maxb / d->Bs - 1;
    if (last > z.lim) last = z.lim;
    if (bytes >= z.maxb) { ne = (last + 1) / al * al - 1; if (ne <= e->Start || (ne - e->Start + 1) * d->Bs < z.minb) ne = last; }
    else { ne = e->Start + Up(bytes / d->Bs, al) - 1; if (ne > last) ne = last; }
    UINT64 nbytes = (ne - e->Start + 1) * d->Bs;
    if (nbytes < z.minb) { Hum(z.minb, mn); SPrint(txt, sizeof(txt), L"It can't be smaller than %s.", mn); Note(L"Resize", txt, A_WARN); return; }
    ResizeTo(d, &z, ne);
}

/* where the selected partition may start: from the end of the partition (or table start) before it to where it
   still ends before the next one; aligned to 1 MiB */
static BOOLEAN MoveLimits(DISK *d, UINT32 slot, UINT64 *lo, UINT64 *hi) {
    GPTE *e = E(d, slot); UINT64 len = e->End - e->Start + 1, al = AlignB(d), a = d->Hdr.First, b = d->Hdr.Last;
    for (UINT32 i = 0; i < d->NEnt; i++) {
        if (i == slot || !Used(d, i)) continue;
        GPTE *o = E(d, i);
        if (o->End < e->Start && o->End + 1 > a) a = o->End + 1;
        if (o->Start > e->End && o->Start - 1 < b) b = o->Start - 1;
    }
    *lo = Up(a, al); if (*lo > e->Start) *lo = e->Start;           /* an unaligned partition may stay where it is */
    if (b + 1 < len) return FALSE;
    *hi = (b + 1 - len) / al * al; if (*hi < e->Start) *hi = e->Start;
    return *hi > *lo || *lo != e->Start;
}
static VOID MoveTo(DISK *d, UINT32 slot, UINT64 ns) {
    GPTE *e = E(d, slot); UINT64 len = e->End - e->Start + 1, os, oe;
    if (ns == e->Start) { StrCpy(Msg, L" It is already there."); return; }
    BOOLEAN data = Orig(d, slot, &os, &oe) && !(d->X[slot].Flags & X_FAT32);
    if (data) {
        CHAR16 txt[600], sz[32]; Hum((oe - os + 1) * d->Bs, sz);
        SPrint(txt, sizeof(txt), L"Moving copies all %s of it to its new place when you apply, which takes a while.\n"
               L"If the power fails or the machine is reset during the copy, the data on it is lost:\n"
               L"make sure you have a backup.\n\n"
               L"An OS that starts from this partition may need its boot entry fixed afterwards\n"
               L"(Windows: Startup Repair; Linux: update GRUB / the EFI entry).\nContinue?", sz);
        if (!Ask(L"Move", txt, A_WARN)) return;
    }
    CHAR16 desc[160], by[32];
    Hum((ns > e->Start ? ns - e->Start : e->Start - ns) * d->Bs, by);
    SPrint(desc, sizeof(desc), L"Move #%d  %s to the %s", slot + 1, by, ns < e->Start ? L"left" : L"right");
    Push(d, desc);
    e->Start = ns; e->End = ns + len - 1;
    BuildRows(d); for (UINT32 r = 0; r < NRows; r++) if (!Rows[r].Free && Rows[r].Slot == slot) Sel = r;
}
static VOID OpMoveTo(DISK *d, UINT64 want) {         /* the partition dragged to start at sector `want` */
    if (!Editable(d, TRUE)) return;
    UINT32 slot = Rows[Sel].Slot; UINT64 lo, hi, al = AlignB(d);
    if (!NotBoot(d, slot)) return;
    if (!MoveLimits(d, slot, &lo, &hi)) { StrCpy(Msg, L" There is no free space next to it."); return; }
    UINT64 ns = (want + al / 2) / al * al;
    if (ns < lo) ns = lo; if (ns > hi) ns = hi;
    MoveTo(d, slot, ns);
}
static VOID OpMove(DISK *d) {
    if (!Editable(d, TRUE)) return;
    UINT32 slot = Rows[Sel].Slot; UINT64 lo, hi, al = AlignB(d);
    if (!NotBoot(d, slot)) return;
    GPTE *e = E(d, slot);
    if (!MoveLimits(d, slot, &lo, &hi)) { Note(L"Move", L"There is no free space before or after this partition to move it into.", A_BOX); return; }
    CHAR16 b4[32], af[32], txt[500], buf[32] = L"0";
    Hum((e->Start - lo) * d->Bs, b4); Hum((hi - e->Start) * d->Bs, af);
    SPrint(txt, sizeof(txt), L"Partition #%d has %s of free space before it and %s after it.\n"
           L"Free space to leave before it after the move (0 = move it all the way left,\nmax = all the way right). Examples: 0, 200M, 1.5G, max", slot + 1, b4, af);
    if (!InputBox(L"Move", txt, buf, 20)) return;
    UINT64 span = (hi - lo) * d->Bs, bytes;
    if (buf[0] == '0' && !buf[1]) bytes = 0;
    else { bytes = ParseSize(buf, span); if (!bytes && !(buf[0] == '0')) { Note(L"Move", L"Couldn't read that size.", A_WARN); return; } }
    if (bytes > span) { CHAR16 mx[32]; Hum(span, mx); SPrint(txt, sizeof(txt), L"There can be at most %s before it.", mx); Note(L"Move", txt, A_WARN); return; }
    UINT64 ns = lo + Up(bytes / d->Bs, al); if (ns > hi) ns = hi;
    MoveTo(d, slot, ns);
}

static VOID OpType(DISK *d) {
    if (!Editable(d, TRUE)) return;
    UINT32 slot = Rows[Sel].Slot; if (!NotBoot(d, slot)) return;
    int t = PickType(L"Change type", TypeIdx(&E(d, slot)->Type)); if (t < 0) return;
    CHAR16 desc[160]; SPrint(desc, sizeof(desc), L"Set type of #%d to %s", slot + 1, Types[t].Name);
    Push(d, desc); E(d, slot)->Type = Types[t].G;
}
static VOID OpName(DISK *d) {
    if (!Editable(d, TRUE)) return;
    UINT32 slot = Rows[Sel].Slot; CHAR16 n[40];
    StrnCpy(n, E(d, slot)->Name, 36); n[36] = 0;
    if (!InputBox(L"Name", L"GPT partition name (up to 35 characters):", n, 35)) return;
    CHAR16 desc[160]; SPrint(desc, sizeof(desc), L"Rename #%d to \"%s\"", slot + 1, n);
    Push(d, desc); SetName(E(d, slot), n);
}
static VOID OpFormat(DISK *d) {
    if (!Editable(d, TRUE)) return;
    UINT32 slot = Rows[Sel].Slot; if (!NotBoot(d, slot)) return;
    UINT64 bytes = (Rows[Sel].E - Rows[Sel].S + 1) * d->Bs;
    if (bytes < FAT32_MIN) { Note(L"Format", L"FAT32 needs at least 34 MiB.", A_WARN); return; }
    FSI *f = Info(d, slot); CHAR16 txt[200];
    SPrint(txt, sizeof(txt), L"Format partition #%d as FAT32?\n%s", slot + 1, f && f->Fs[0] ? L"Everything on it will be erased when you apply." : L"");
    if (!Ask(L"Format", txt, f && f->Fs[0] ? A_WARN : A_BOX)) return;
    CHAR8 lab[12]; if (!AskLabel(lab)) return;
    CHAR16 desc[160], sz[32]; Hum(bytes, sz); SPrint(desc, sizeof(desc), L"Format #%d (%s) as FAT32", slot + 1, sz);
    Push(d, desc); d->X[slot].Flags = (UINT8)((d->X[slot].Flags | X_FAT32) & ~X_FSRESIZE); CopyMem(d->X[slot].Label, lab, 12);
}
static VOID OpNewGpt(DISK *d) {
    if (d->Ro) { Note(L"Read-only", L"This disk is read-only.", A_WARN); return; }
    if (d->BootDisk) { Note(L"Protected", L"OpenCore is on this disk, so its partition table can't be replaced here.", A_WARN); return; }
    if (!Ask(L"New GPT", L"Create a new, EMPTY GPT partition table on this disk?\nAll partitions on it will be lost when you apply.", A_WARN)) return;
    Push(d, L"Create new empty GPT partition table");
    UINT32 ne = 128, esz = 128; UINT64 es = Up((UINT64)ne * esz, d->Bs) / d->Bs;
    if (d->Ent) FreePool(d->Ent); if (d->X) FreePool(d->X);      /* Push kept copies for undo */
    d->Ent = AllocateZeroPool((UINTN)ne * esz); d->X = AllocateZeroPool(sizeof(ENTX) * ne);
    d->NEnt = ne; d->ESz = esz; d->Kind = K_GPT; d->NewTable = TRUE; d->Repair = FALSE;
    StrCpy(d->Status, L"New GPT pending: nothing is written until you Apply.");
    ZeroMem(&d->Hdr, sizeof(d->Hdr));
    d->Hdr.Sig = GPT_SIG; d->Hdr.Rev = 0x00010000; d->Hdr.HSize = 92; d->Hdr.My = 1; d->Hdr.Alt = d->NBlk - 1;
    d->Hdr.First = 2 + es; d->Hdr.Last = d->NBlk - 2 - es; NewGuid(&d->Hdr.DiskGuid);
    d->Hdr.EntLba = 2; d->Hdr.NEnt = ne; d->Hdr.ESz = esz;
    Sel = 0;
}

static VOID OpInfo(DISK *d) {
    if (!NRows) return;
    ROW *r = &Rows[Sel]; CHAR16 t[1500], sz[32], a[32], b[32];
    Hum((r->E - r->S + 1) * d->Bs, sz);
    if (r->Free) { SPrint(t, sizeof(t), L"Unallocated space\nSectors %ld - %ld\nSize %s", r->S, r->E, sz); Note(L"Info", t, A_BOX); return; }
    if (d->Kind == K_MBR) {
        FSI *f = &d->MInfo[r->Slot];
        SPrint(t, sizeof(t), L"MBR partition %d, type 0x%02x\nSectors %ld - %ld\nSize %s\nFile system: %s  %s", r->Slot + 1, d->MT[r->Slot], r->S, r->E, sz, f->Fs, f->Label);
        Note(L"Info", t, A_BOX); return;
    }
    GPTE *e = E(d, r->Slot); FSI *f = Info(d, r->Slot); int ti = TypeIdx(&e->Type);
    CHAR16 nm[40], tg[40], ug[40]; StrnCpy(nm, e->Name, 36); nm[36] = 0; GuidStr(&e->Type, tg); GuidStr(&e->Uniq, ug);
    a[0] = b[0] = 0; if (f && f->FsBytes) Hum(f->FsBytes, a); if (f && f->Used) Hum(f->Used, b);
    SPrint(t, sizeof(t), L"Partition #%d  \"%s\"\nType: %s\n      %s\nUnique GUID: %s\nSectors %ld - %ld (%ld)\nSize %s, starts at %ld KiB\n"
           L"Attributes 0x%lx\nFile system: %s%s%s\nFile system size: %s   Used: %s%s",
           r->Slot + 1, nm, ti >= 0 ? Types[ti].Name : L"unknown", tg, ug, e->Start, e->End, e->End - e->Start + 1, sz,
           e->Start * d->Bs / 1024, e->Attr, f ? f->Fs : L"(pending)", f && f->Label[0] ? L"  label " : L"", f ? f->Label : L"",
           a[0] ? a : L"?", b[0] ? b : L"?", IsBoot(d, r->Slot) ? L"\nOpenCore is on this partition, so it is protected." : L"");
    Note(L"Info", t, A_BOX);
}

/* ---------------------------------------------------------------- apply */
static EFI_STATUS Zero(DISK *d, UINT64 off, UINT64 len, UINT8 *z, UINTN zl) {
    while (len) { UINTN n = len > zl ? zl : (UINTN)len; EFI_STATUS s = Wr(d, off, n, z); if (EFI_ERROR(s)) return s; off += n; len -= n; }
    return EFI_SUCCESS;
}
static EFI_STATUS WriteGpt(DISK *d, CHAR16 *err) {
    UINTN esz = (UINTN)d->NEnt * d->ESz, rsz = (UINTN)Up(esz, d->Bs); UINT64 es = rsz / d->Bs;
    UINT8 *buf = AllocateZeroPool(rsz), *sec = AllocateZeroPool(d->Bs); EFI_STATUS st;
    if (!buf || !sec) { StrCpy(err, L"out of memory"); return EFI_OUT_OF_RESOURCES; }
    CopyMem(buf, d->Ent, esz);
    GPTH h = d->Hdr; h.Sig = GPT_SIG; h.Rev = 0x00010000; h.HSize = 92; h.Rsv = 0; h.ECrc = Crc(d->Ent, esz);
    if (h.Alt >= d->NBlk || h.Alt <= h.Last) h.Alt = d->NBlk - 1;
    GPTH bh = h; bh.My = h.Alt; bh.Alt = 1; bh.EntLba = h.Alt - es;
    if (bh.EntLba <= h.Last) { StrCpy(err, L"backup GPT would overlap partitions"); st = EFI_VOLUME_CORRUPTED; goto out; }
    h.My = 1; h.HCrc = 0; h.HCrc = Crc(&h, 92); bh.HCrc = 0; bh.HCrc = Crc(&bh, 92);
    if (d->NewTable) {     /* protective MBR */
        UINT8 *m = sec; ZeroMem(m, d->Bs);
        m[446 + 1] = 0x00; m[446 + 2] = 0x02; m[446 + 4] = 0xEE; m[446 + 5] = 0xFF; m[446 + 6] = 0xFF; m[446 + 7] = 0xFF;
        P32(m + 446 + 8, 1); P32(m + 446 + 12, d->NBlk - 1 > 0xFFFFFFFFULL ? 0xFFFFFFFF : (UINT32)(d->NBlk - 1));
        m[510] = 0x55; m[511] = 0xAA;
        if (ERR(st = Wr(d, 0, d->Bs, m))) goto werr;
    }
    if (ERR(st = Wr(d, h.EntLba * d->Bs, rsz, buf))) goto werr;
    ZeroMem(sec, d->Bs); CopyMem(sec, &h, 92);
    if (ERR(st = Wr(d, d->Bs, d->Bs, sec))) goto werr;
    if (ERR(st = Wr(d, bh.EntLba * d->Bs, rsz, buf))) goto werr;
    ZeroMem(sec, d->Bs); CopyMem(sec, &bh, 92);
    if (ERR(st = Wr(d, bh.My * d->Bs, d->Bs, sec))) goto werr;
    goto out;
werr:
    StrCpy(err, L"disk write error");
out:
    FreePool(buf); FreePool(sec);
    return st;
}

/* copy a partition's data to its new place: front to back when it moves left, back to front when it moves right,
   so an overlap is never read after it has been overwritten */
static EFI_STATUS MoveData(DISK *d, UINT32 slot, UINT64 from, UINT64 to, UINT64 bytes) {
    UINTN cl = 16 * MIB; UINT8 *b = NULL;
    while (!b && cl >= 64 * 1024) { b = AllocatePool(cl); if (!b) cl /= 2; }
    if (!b) return EFI_OUT_OF_RESOURCES;
    CHAR8 what[40] = "Moving partition #"; UINTN wl = 18;
    if (slot + 1 >= 100) what[wl++] = (CHAR8)('0' + (slot + 1) / 100);
    if (slot + 1 >= 10) what[wl++] = (CHAR8)('0' + (slot + 1) / 10 % 10);
    what[wl++] = (CHAR8)('0' + (slot + 1) % 10); what[wl] = 0;
    EFI_STATUS st = EFI_SUCCESS; UINT64 done = 0;
    while (done < bytes && !EFI_ERROR(st)) {
        UINT64 n = bytes - done < cl ? bytes - done : cl;
        UINT64 off = to < from ? done : bytes - done - n;
        st = Rd(d, from + off, (UINTN)n, b);
        if (!EFI_ERROR(st)) st = Wr(d, to + off, (UINTN)n, b);
        done += n;
        Progress(what, (UINT32)(done * 1000 / bytes));
    }
    FreePool(b);
    return st;
}
static EFI_STATUS MoveAll(DISK *d, CHAR16 *err) {
    UINT32 n = 0, slot[MAXMOVE]; UINT64 from[MAXMOVE], to[MAXMOVE], len[MAXMOVE]; BOOLEAN done[MAXMOVE];
    for (UINT32 i = 0; i < d->NEnt; i++) {
        UINT64 os, oe; GPTE *e = E(d, i);
        if (!Used(d, i) || (d->X[i].Flags & X_FAT32) || !Orig(d, i, &os, &oe) || os == e->Start) continue;
        if (n == MAXMOVE) { StrCpy(err, L"too many moved partitions at once: apply some first"); return EFI_ABORTED; }
        UINT64 ol = oe - os + 1, nl = e->End - e->Start + 1;
        slot[n] = i; from[n] = os * d->Bs; to[n] = e->Start * d->Bs; len[n] = (ol < nl ? ol : nl) * d->Bs; done[n] = FALSE; n++;
    }
    for (UINT32 left = n; left;) {
        UINT32 pick = n;
        for (UINT32 k = 0; k < n && pick == n; k++) {
            if (done[k]) continue;
            BOOLEAN clash = FALSE;     /* would this copy land on another partition's data that hasn't moved yet? */
            for (UINT32 j = 0; j < n && !clash; j++)
                if (j != k && !done[j] && to[k] < from[j] + len[j] && from[j] < to[k] + len[k]) clash = TRUE;
            if (!clash) pick = k;
        }
        if (pick == n) { StrCpy(err, L"the moves depend on each other in a circle: apply them one at a time"); return EFI_ABORTED; }
        EFI_STATUS st = MoveData(d, slot[pick], from[pick], to[pick], len[pick]);
        if (EFI_ERROR(st)) { SPrint(err, 240, L"read/write error while moving #%d (%r): its data is now partly moved", slot[pick] + 1, st); return st; }
        FSDEV fd; FSCTX fx;
        FsDev(&fd, &fx, d, to[pick] / d->Bs, len[pick] / d->Bs);
        fs_fix_offset(&fd, to[pick] / d->Bs);
        done[pick] = TRUE; left--;
    }
    return EFI_SUCCESS;
}

static VOID OpApply(DISK *d) {
    if (!d->NOps) { StrCpy(Msg, L" Nothing to apply."); return; }
    CHAR16 t[2048]; UINTN n = 0;
    n += SPrint(t, sizeof(t), L"Apply %d operation%s to %s?\n\n", d->NOps, d->NOps == 1 ? L"" : L"s", d->Name);
    for (UINT32 i = 0; i < d->NOps && i < 18; i++) n += SPrint(t + n, sizeof(t) - n * 2, L"  %d. %s\n", i + 1, d->Op[i]);
    if (d->NOps > 18) n += SPrint(t + n, sizeof(t) - n * 2, L"  ...\n");
    SPrint(t + n, sizeof(t) - n * 2, L"\nMake sure you have backups. Writing can't be undone.");
    if (!Ask(L"Apply", t, A_WARN)) return;
    CHAR16 err[240] = L""; EFI_STATUS st = EFI_SUCCESS;
    BOOLEAN gptdone = FALSE;
    /* 1. file systems that shrink, while their partitions are still the old size */
    for (UINT32 i = 0; !EFI_ERROR(st) && i < d->NEnt; i++) {
        UINT64 os, oe; GPTE *e = E(d, i);
        if (!Used(d, i) || !(d->X[i].Flags & X_FSRESIZE) || !Orig(d, i, &os, &oe) || e->End - e->Start >= oe - os) continue;
        FSI *f = Info(d, i); FSDEV fd; FSCTX fx;
        FsDev(&fd, &fx, d, os, oe - os + 1);
        int r = FsResize(FsKind(f), &fd, (e->End - e->Start + 1) * d->Bs);
        if (r) { CHAR16 w[200]; A2U(w, fd.err, 200); SPrint(err, sizeof(err), L"shrinking the %s file system of #%d failed: %s", f->Fs, i + 1, w); st = EFI_ABORTED; }
    }
    /* 1b. moved partitions: their data, to the new place (in an order where no copy lands on data still to be moved) */
    if (!EFI_ERROR(st)) st = MoveAll(d, err);
    /* 2. the partition table */
    if (!EFI_ERROR(st)) { Progress("Writing the partition table", 0); st = WriteGpt(d, err); gptdone = !EFI_ERROR(st); }
    /* 3. file systems that grow into their bigger partitions; new partitions; formats */
    UINTN zl = (UINTN)MIB; UINT8 *z = AllocateZeroPool(zl);
    for (UINT32 i = 0; !EFI_ERROR(st) && i < d->NEnt; i++) {
        if (!Used(d, i) || !d->X[i].Flags) continue;
        GPTE *e = E(d, i); UINT64 len = (e->End - e->Start + 1) * d->Bs, os, oe;
        if ((d->X[i].Flags & X_FSRESIZE) && Orig(d, i, &os, &oe) && e->End - e->Start > oe - os) {
            FSI *f = Info(d, i); FSDEV fd; FSCTX fx;
            FsDev(&fd, &fx, d, e->Start, e->End - e->Start + 1);
            int r = FsResize(FsKind(f), &fd, len);
            if (r) { CHAR16 w[200]; A2U(w, fd.err, 200); SPrint(err, sizeof(err), L"growing the %s file system of #%d failed: %s\n(the partition itself has been resized)", f->Fs, i + 1, w); st = EFI_ABORTED; }
        }
        if (!EFI_ERROR(st) && (d->X[i].Flags & X_WIPE)) {   /* clear old signatures at the start (and a stale GPT/NTFS copy at the end) */
            Progress("Clearing the new partition", 0);
            st = Zero(d, e->Start * d->Bs, len < MIB ? len : MIB, z, zl);
            if (!EFI_ERROR(st) && len > 2 * MIB) st = Zero(d, e->Start * d->Bs + len - MIB, MIB, z, zl);
            if (EFI_ERROR(st)) StrCpy(err, L"write error while clearing a new partition");
        }
        if (!EFI_ERROR(st) && (d->X[i].Flags & X_FAT32)) {
            FSDEV fd; FSCTX fx; FsDev(&fd, &fx, d, e->Start, e->End - e->Start + 1);
            Progress("Formatting FAT32", 0);
            if (fat32_mkfs(&fd, e->Start, (const char *)d->X[i].Label, (u32)Rnd64())) {
                CHAR16 w[200]; A2U(w, fd.err, 200); SPrint(err, sizeof(err), L"FAT32 format of #%d failed: %s", i + 1, w); st = EFI_ABORTED;
            }
        }
    }
    if (z) FreePool(z);
    d->Bio->FlushBlocks(d->Bio);
    if (EFI_ERROR(st)) {
        SPrint(t, sizeof(t), L"%s\n\n%s", err, gptdone ? L"The partition table was written; the disk has been re-read."
                                                         : L"Nothing was written to the partition table; the disk has been re-read.");
        Note(L"Error", t, A_WARN);
    }
    LoadDisk(d);
    if (!EFI_ERROR(st)) {
        StrCpy(Msg, L" All operations applied.");
        if (Ask(L"Done", L"All operations were applied.\n\nThe firmware and OpenCore only see the new layout after a restart.\nRestart now?", A_BOX))
            RT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    }
}

static VOID Help(VOID) {
    CHAR16 t[2400], p[120] = L"";
    if (Gfx) GuiPointerInfo(p, sizeof(p));
    SPrint(t, sizeof(t),
         L"Up/Down select a partition or free space; Tab / Left / Right switch disk.%s\n"
         L"\n"
         L"N  new partition in the selected free space (1 MiB aligned)\n"
         L"D  delete the partition           R  resize it (the start stays put)\n"
         L"M  move it into free space before or after it (data is copied on Apply)\n"
         L"T  change its type                L  change its GPT name\n"
         L"F  format it as FAT32             I / Enter  details\n"
         L"G  create a new, empty GPT on the disk\n"
         L"A  apply the pending operations   U  undo the last one\n"
         L"Q / Esc  quit back to OpenCore\n"
         L"\n"
         L"Nothing is written until you Apply. FAT32 and ext2/3/4 are resized with their\n"
         L"partition (data is moved when shrinking). Other file systems: the partition can\n"
         L"shrink only down to the size of the file system inside (shrink it from its own\n"
         L"OS first), and growing leaves the file system as it is.\n"
         L"Partitions holding OpenCore are protected ([OC]).%s%s",
         Gfx ? L" Click to select; click again for details." : L"", p[0] ? L"\n\n" : L"", p);
    Note(L"Help", t, A_BOX);
}

/* ---------------------------------------------------------------- main */
/* light or dark: OpenCanopy's Chardonnay pictures are light, the others dark; failing that, the
   boot picker's background colour (DefaultBackgroundColor, BGRA, in OpenCore's NVRAM vendor GUID) */
static EFI_GUID OcVendorGuid = { 0x4D1EDE05, 0x38C7, 0x4A6A, { 0x9C, 0xC6, 0x4B, 0xCC, 0xA8, 0xB3, 0x8C, 0x14 } };
static CHAR8 *Find8(CHAR8 *h, UINTN n, CHAR8 *w) {
    UINTN m = 0; while (w[m]) m++;
    for (UINTN i = 0; i + m <= n; i++) if (!CompareMem(h + i, w, m)) return h + i;
    return NULL;
}
static UINT32 DetectTheme(EFI_LOADED_IMAGE *li) {
    EFI_FILE_IO_INTERFACE *fs = NULL; EFI_FILE *root = NULL, *f = NULL;
    if (li && !EFI_ERROR(BS->HandleProtocol(li->DeviceHandle, &FileSystemProtocol, (VOID **)&fs)) && fs &&
        !EFI_ERROR(fs->OpenVolume(fs, &root)) &&
        !EFI_ERROR(root->Open(root, &f, L"\\EFI\\OC\\config.plist", EFI_FILE_MODE_READ, 0))) {
        UINTN n = 1 << 20; CHAR8 *b = AllocatePool(n);
        if (b && !EFI_ERROR(f->Read(f, &n, b))) {
            CHAR8 *k = Find8(b, n, (CHAR8 *)"<key>PickerVariant</key>");
            if (k) {
                CHAR8 *v = Find8(k, n - (UINTN)(k - b), (CHAR8 *)"<string>"), *e = v ? Find8(v, n - (UINTN)(v - b), (CHAR8 *)"</string>") : NULL;
                if (e && Find8(v, (UINTN)(e - v), (CHAR8 *)"Chardonnay")) { FreePool(b); f->Close(f); root->Close(root); return THEME_LIGHT; }
                if (e && !Find8(v, (UINTN)(e - v), (CHAR8 *)"Auto")) { FreePool(b); f->Close(f); root->Close(root); return THEME_DARK; }
            }
        }
        if (b) FreePool(b);
        f->Close(f);
    }
    if (root) root->Close(root);
    UINT8 c[4]; UINTN cs = sizeof(c); UINT32 at;
    if (!EFI_ERROR(RT->GetVariable(L"DefaultBackgroundColor", &OcVendorGuid, &at, &cs, c)) && cs >= 3) {
        UINT32 luma = (c[2] * 299 + c[1] * 587 + c[0] * 114) / 1000;   /* B, G, R */
        if (luma > 140) return THEME_LIGHT;
    }
    return THEME_DARK;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab) {
    InitializeLib(image, systab);
    BS->SetWatchdogTimer(0, 0, 0, NULL);
    EFI_LOADED_IMAGE *li = NULL;
    if (!EFI_ERROR(BS->HandleProtocol(image, &LoadedImageProtocol, (VOID **)&li))) {
        EFI_GUID *g = HdGuid(DevicePathFromHandle(li->DeviceHandle), FALSE);
        if (g) AddBoot(g);                    /* OpenCore passes the real path with RealPath = true */
    }
    UINTN c, r;
    if (EFI_ERROR(ST->ConOut->QueryMode(ST->ConOut, ST->ConOut->Mode->Mode, &c, &r)) || c < 80 || r < 25) {
        ST->ConOut->SetMode(ST->ConOut, 0); ST->ConOut->QueryMode(ST->ConOut, ST->ConOut->Mode->Mode, &c, &r);
    }
    W = c < 511 ? c : 511; H = r;
    ST->ConOut->EnableCursor(ST->ConOut, FALSE);
    /* options (Misc -> Tools -> Arguments): "text" = the text UI, "nomouse" = no pointer */
    BOOLEAN wanttext = FALSE, nomouse = FALSE; UINT32 theme = 0;
    if (li && li->LoadOptions && li->LoadOptionsSize >= 2) {
        CHAR16 *o = li->LoadOptions; UINTN n = li->LoadOptionsSize / 2;
        for (UINTN i = 0; i + 3 < n; i++) {
            if ((o[i] == 't' || o[i] == 'T') && o[i + 1] == 'e' && o[i + 2] == 'x' && o[i + 3] == 't') wanttext = TRUE;
            if (i + 6 < n && o[i] == 'n' && o[i + 1] == 'o' && o[i + 2] == 'm' && o[i + 3] == 'o' && o[i + 4] == 'u') nomouse = TRUE;
            if (i + 7 < n && !StrnCmp(o + i, L"theme=", 6)) theme = o[i + 6] == 'l' || o[i + 6] == 'L' ? THEME_LIGHT : THEME_DARK;
        }
    }
    Vw = AllocateZeroPool(sizeof(VIEW));
    if (!Vw) return EFI_OUT_OF_RESOURCES;
    Cls();
    At(0, 0, A_NORM, L"Scanning disks...", 40);
    Disks = AllocateZeroPool(sizeof(DISK) * MAXDISK);
    if (!Disks) return EFI_OUT_OF_RESOURCES;
    ConnectAll();
    ScanVolumes();
    ScanDisks();
    if (!NDisks) { Cls(); Print(L"No disks found. Press any key.\n"); Key(); return EFI_SUCCESS; }
    for (UINT32 i = 0; i < NDisks; i++) if (Disks[i].BootDisk) { Cur = i; break; }
    if (!wanttext) { if (!theme) theme = DetectTheme(li); Gfx = GuiInit(!nomouse, theme); }
    Cls();
    for (;;) {
        DISK *d = &Disks[Cur];
        Draw();
        EFI_INPUT_KEY k = Key(); CHAR16 ch = k.UnicodeChar; if (ch >= 'A' && ch <= 'Z') ch += 32;
        Msg[0] = 0;
        BOOLEAN popup = TRUE;
        if (k.ScanCode == SC_UP) { if (Sel) Sel--; popup = FALSE; }
        else if (k.ScanCode == SC_DOWN) { if (Sel + 1 < NRows) Sel++; popup = FALSE; }
        else if (k.ScanCode == SC_HOME) { Sel = 0; popup = FALSE; }
        else if (k.ScanCode == SC_END) { Sel = NRows ? NRows - 1 : 0; popup = FALSE; }
        else if (k.ScanCode == SC_PGUP) { Sel = Sel > 10 ? Sel - 10 : 0; popup = FALSE; }
        else if (k.ScanCode == SC_PGDN) { Sel = Sel + 10 < NRows ? Sel + 10 : (NRows ? NRows - 1 : 0); popup = FALSE; }
        else if (ch == '\t' || k.ScanCode == SC_RIGHT) { Cur = (Cur + 1) % NDisks; Sel = Top = 0; popup = FALSE; }
        else if (k.ScanCode == SC_LEFT) { Cur = (Cur + NDisks - 1) % NDisks; Sel = Top = 0; popup = FALSE; }
        else if (k.ScanCode == UI_DISK) { UINT32 c = GuiClickDisk(); if (c < NDisks && c != Cur) { Cur = c; Sel = Top = 0; } popup = FALSE; }
        else if (k.ScanCode == UI_DRAG) { UINT32 r = GuiClickRow(); if (r < NRows) { Sel = r; OpResizeTo(d, GuiDragEnd()); } }
        else if (k.ScanCode == UI_ROW) { UINT32 r = GuiClickRow(); if (r == Sel) OpInfo(d); else { if (r < NRows) Sel = r; popup = FALSE; } }
        else if (ch == 'n') OpNew(d);
        else if (ch == 'd' || k.ScanCode == 8 /* Delete */) OpDelete(d);
        else if (ch == 'r') OpResize(d);
        else if (ch == 'm') OpMove(d);
        else if (k.ScanCode == UI_MOVE) { UINT32 r = GuiClickRow(); if (r < NRows) { Sel = r; OpMoveTo(d, GuiMoveStart()); } }
        else if (ch == 't') OpType(d);
        else if (ch == 'l') OpName(d);
        else if (ch == 'f') OpFormat(d);
        else if (ch == 'g') OpNewGpt(d);
        else if (ch == 'i' || ch == CHAR_CARRIAGE_RETURN) OpInfo(d);
        else if (ch == 'u') { Undo(d); popup = FALSE; }
        else if (ch == 'a') OpApply(d);
        else if (ch == 'h' || ch == '?' || k.ScanCode == SC_F1) Help();
        else if (ch == 'q' || k.ScanCode == SC_ESC) {
            UINT32 p = 0; for (UINT32 i = 0; i < NDisks; i++) p += Disks[i].NOps;
            if (!p || Ask(L"Quit", L"Discard the pending operations and quit?", A_WARN)) break;
        } else popup = FALSE;
        if (popup) Cls();
    }
    if (Gfx) { GuiDone(); Gfx = FALSE; }
    ST->ConOut->SetAttribute(ST->ConOut, A_NORM);
    ST->ConOut->ClearScreen(ST->ConOut);
    ST->ConOut->EnableCursor(ST->ConOut, TRUE);
    return EFI_SUCCESS;
}
